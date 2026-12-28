/*
 * A fake xHCI controller and scripted USB devices, for a test of the HID part of
 * iokit/Kernel/arm/dtv_xhci.c on the host: QEMU models neither the xHCI of the BCM2712 nor
 * a composite HID receiver.  Built and run by tests/test_xhci_hid.py, which compiles this
 * file with dtv_xhci.c included, under ASan and UBSan.
 *
 * The fake answers the registers the core uses, with the semantics it relies on: a port
 * reset enables a USB2 port, a command completes on its doorbell, a control transfer runs
 * when EP0 is rung, an interrupt IN transfer moves when the device has a report.  It is
 * strict on purpose: it fails the test when the core asks for what a real controller
 * refuses — a Configure Endpoint whose Context Entries is below an endpoint already
 * running (X/§6.2.2), an endpoint configured twice, a command or a transfer on a disabled
 * slot, a second SET_CONFIGURATION on one device, an event ring left to overflow.
 *
 * The bus addresses the core is given are the host pointers themselves, so the fake reads
 * and writes the rings and contexts directly.  Every check prints one line on failure; the
 * last line is "N checks, F failed".  The mode "trace-kbd" runs only the single-keyboard
 * scenario and prints the trace of every command, request, doorbell and log line, so the
 * test can diff it against a build of the core from before the composite-device change
 * (compiled with -DDTV_XHCI_HOST_LEGACY=1, which compiles out everything that only exists
 * after it).
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dtv_xhci.c"

#define FAKE_OP_BASE 0x20u   /* CAPLENGTH: the operational registers */
#define FAKE_RT_BASE 0x1000u /* RTSOFF: the runtime registers */
#define FAKE_DB_BASE 0x2000u /* DBOFF: the doorbell array */
#define FAKE_IR (FAKE_RT_BASE + DTV_XHCI_IR0)
#define FAKE_MAX_SLOTS 8u
#define FAKE_MAX_PORTS 2u
#define FAKE_REG_WORDS 0x1000u /* 16 KiB of register file */
#define FAKE_MAX_IFACES 8u
#define FAKE_MAX_EPS 8u
#define FAKE_MAX_CMDS 512u
#define FAKE_MAX_REQS 512u
#define FAKE_TRACE_SIZE (200u * 1024u)
#define FAKE_LOG_SIZE (32u * 1024u)
#define FAKE_MAX_REPORTS 64u
#define FAKE_RING_GUARD 64u /* a ring walk may not take more TRBs than this */

#define F_LO32(v) ((uint32_t)((v) & 0xffffffffu))
#define F_HI32(v) ((uint32_t)((v) >> 32))
#define F_TRB(bus) ((uint32_t *)(uintptr_t)(bus))

static unsigned int checks;
static unsigned int failures;

#define CHECK(condition)                                                                           \
	do {                                                                                       \
		checks++;                                                                          \
		if (!(condition)) {                                                                \
			failures++;                                                                \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, #condition);                \
		}                                                                                  \
	} while (0)

/* ---- The scripted device ---------------------------------------------------------------- */

struct fake_iface {
	uint8_t number;
	const uint8_t *report_desc;
	uint32_t report_desc_len;
	bool stall_report;  /* STALL the GET_DESCRIPTOR of its report descriptor */
	bool vanish_report; /* leave the port when its report descriptor is requested */
};

struct fake_ep_data {
	uint8_t ep_addr;
	uint8_t report[64];
	uint32_t report_len;
	uint32_t pending;  /* copies of report left to deliver */
	uint32_t stall_cc; /* one-shot completion code to inject, 0 = none */
};

struct fake_dev {
	uint32_t speed;
	uint16_t vid;
	uint16_t pid;
	uint8_t ep0_mps;
	uint8_t cfg_buf[DTV_XHCI_CTRL_BUF]; /* its configuration descriptor, copied */
	const uint8_t *cfg;
	uint32_t cfg_len;
	struct fake_iface iface[FAKE_MAX_IFACES];
	uint32_t iface_count;
	struct fake_ep_data ep[FAKE_MAX_EPS];
	uint32_t ep_count;
	bool stall_set_protocol;
	bool stall_set_idle;
	bool configured; /* runtime: SET_CONFIGURATION seen since the connect */
};

/* ---- The fake controller ----------------------------------------------------------------- */

struct fake_port {
	bool connected;
	bool enabled;
	uint32_t speed;
	uint32_t change; /* the change bits, RW1CS */
	bool addressed;	 /* its device has an address: only a port reset takes it back */
	uint32_t resets;
	struct fake_dev *dev;
};

struct fake_ep {
	bool valid;
	uint32_t type;
	uint64_t deq;	/* bus address of the next TRB to consume */
	uint32_t cycle; /* the consumer cycle state */
	bool halted;
	uint32_t mps;
};

struct fake_slot {
	bool enabled;
	bool addressed;
	uint32_t port;
	uint32_t speed;
	struct fake_dev *dev;
	struct fake_ep ep[32];
};

struct fake_cmd_rec {
	uint32_t type;
	uint32_t slot;
	uint32_t dci;
	uint32_t entries;
	uint32_t cc;
};

struct fake_req_rec {
	uint8_t type;
	uint8_t req;
	uint16_t value;
	uint16_t index;
	uint16_t length;
	uint32_t cc;
	uint32_t actual;
};

struct fake {
	uint32_t regs[FAKE_REG_WORDS];
	struct fake_port ports[FAKE_MAX_PORTS];
	struct fake_slot slots[FAKE_MAX_SLOTS + 1u];
	/* the command ring, from CRCR */
	uint64_t cmd_deq;
	uint32_t cmd_cycle;
	uint32_t crcr_lo;
	/* the event ring, from ERSTBA */
	uint64_t event_base;
	uint32_t event_size;
	uint32_t ev_enq;
	uint32_t ev_cycle;
	uint32_t erstba_lo;
	uint64_t clock_us;
	uint32_t allocs_outstanding;
	uint32_t allocs_total;
	uint32_t strict_count;
	struct fake_cmd_rec cmds[FAKE_MAX_CMDS];
	uint32_t ncmds;
	struct fake_req_rec reqs[FAKE_MAX_REQS];
	uint32_t nreqs;
	char trace[FAKE_TRACE_SIZE];
	char log_text[FAKE_LOG_SIZE];
};

struct host_report {
	uint32_t unit;
	uint32_t len;
	uint8_t data[64];
};

static struct host_report g_reports[FAKE_MAX_REPORTS];
static uint32_t g_nreports;

static void fake_trace(struct fake *f, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	size_t used = strlen(f->trace);
	size_t n;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	n = strlen(buf);
	if (used + n + 2u < FAKE_TRACE_SIZE) {
		memcpy(f->trace + used, buf, n);
		f->trace[used + n] = '\n';
		f->trace[used + n + 1u] = '\0';
	}
}

/* What a real controller refuses: the test fails. */
static void fake_strict(struct fake *f, const char *fmt, ...)
{
	char buf[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	checks++;
	failures++;
	f->strict_count++;
	printf("FAIL strict: %s\n", buf);
	fake_trace(f, "STRICT %s", buf);
}

static void fake_post_event(struct fake *f, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3)
{
	uint64_t erdp;
	uint32_t deq;
	uint32_t next;
	uint32_t *t;

	if (f->event_base == 0u) {
		fake_strict(f, "an event before the event ring was programmed");
		return;
	}
	next = f->ev_enq + 1u;
	if (next == f->event_size) {
		next = 0u;
	}
	/* The space left is what the core acknowledged with ERDP (X/§5.5.2.3.3). */
	erdp = ((uint64_t)f->regs[(FAKE_IR + DTV_XHCI_ERDP_HI) / 4u] << 32) |
	       (f->regs[(FAKE_IR + DTV_XHCI_ERDP_LO) / 4u] & ~0xfu);
	if (erdp < f->event_base) {
		fake_strict(f, "ERDP below the event ring");
		return;
	}
	deq = (uint32_t)((erdp - f->event_base) / 16u) % f->event_size;
	if (next == deq) {
		fake_strict(f, "the event ring overflows");
		return;
	}
	t = F_TRB(f->event_base + 16u * f->ev_enq);
	t[0] = w0;
	t[1] = w1;
	t[2] = w2;
	t[3] = w3 | f->ev_cycle;
	f->ev_enq = next;
	if (next == 0u) {
		f->ev_cycle ^= 1u;
	}
}

static void fake_post_cmd(struct fake *f, uint64_t trb, uint32_t cc, uint32_t slot)
{
	fake_post_event(f, F_LO32(trb), F_HI32(trb), cc << 24,
			DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_COMMAND_EVT) | (slot << 24));
}

static void fake_post_xfer(struct fake *f, uint64_t trb, uint32_t cc, uint32_t residual,
			   uint32_t slot, uint32_t ep)
{
	fake_post_event(f, F_LO32(trb), F_HI32(trb), (cc << 24) | (residual & 0xffffffu),
			DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_TRANSFER_EVT) | (ep << 16) | (slot << 24));
}

static void fake_post_port(struct fake *f, uint32_t port)
{
	fake_post_event(f, port << 24, 0u, DTV_XHCI_CC_SUCCESS << 24,
			DTV_XHCI_TRB_TYPE(DTV_XHCI_TRB_PORT_EVT));
}

/* ---- The device model -------------------------------------------------------------------- */

static struct fake_iface *fake_dev_iface(struct fake_dev *d, uint8_t number)
{
	uint32_t i;

	for (i = 0; i < d->iface_count; i++) {
		if (d->iface[i].number == number) {
			return &d->iface[i];
		}
	}
	return NULL;
}

static struct fake_ep_data *fake_dev_ep(struct fake_dev *d, uint8_t ep_addr)
{
	uint32_t i;

	for (i = 0; i < d->ep_count; i++) {
		if (d->ep[i].ep_addr == ep_addr) {
			return &d->ep[i];
		}
	}
	return NULL;
}

/*
 * One control request of the scripted device.  Returns the completion code of the transfer;
 * for an IN request with a data stage, fills data and sets *actual.
 */
static uint32_t fake_dev_request(struct fake *f, struct fake_slot *s, const uint8_t su[8],
				 uint8_t *data, uint32_t len, uint32_t *actual)
{
	struct fake_dev *d = s->dev;
	uint8_t type = su[0];
	uint8_t req = su[1];
	uint16_t value = (uint16_t)(su[2] | ((uint16_t)su[3] << 8));
	uint16_t index = (uint16_t)(su[4] | ((uint16_t)su[5] << 8));
	uint32_t n;

	*actual = 0u;
	if ((type == 0x80u || type == 0x81u) && req == DTV_USB_REQ_GET_DESCRIPTOR) {
		uint8_t dt = (uint8_t)(value >> 8);

		if (data == NULL) {
			return DTV_XHCI_CC_STALL;
		}
		if (dt == DTV_USB_DT_DEVICE) {
			uint8_t dd[18] = {18u,
					  DTV_USB_DT_DEVICE,
					  0x00u,
					  0x02u,
					  0u,
					  0u,
					  0u,
					  d->ep0_mps,
					  (uint8_t)(d->vid & 0xffu),
					  (uint8_t)(d->vid >> 8),
					  (uint8_t)(d->pid & 0xffu),
					  (uint8_t)(d->pid >> 8),
					  0x00u,
					  0x01u,
					  0u,
					  0u,
					  0u,
					  1u};
			n = len < 18u ? len : 18u;
			memcpy(data, dd, n);
			*actual = n;
			return DTV_XHCI_CC_SUCCESS;
		}
		if (dt == DTV_USB_DT_CONFIG) {
			n = len < d->cfg_len ? len : d->cfg_len;
			memcpy(data, d->cfg, n);
			*actual = n;
			return DTV_XHCI_CC_SUCCESS;
		}
		if (dt == DTV_USB_DT_HID_REPORT) {
			struct fake_iface *it = fake_dev_iface(d, (uint8_t)(index & 0xffu));

			if (it == NULL || it->stall_report) {
				return DTV_XHCI_CC_STALL;
			}
			if (it->vanish_report) {
				/* The device dies mid-transfer: the port event goes first. */
				struct fake_port *p = &f->ports[s->port - 1u];

				fake_trace(f, "PORT %u vanishes mid-transfer", s->port);
				p->connected = false;
				p->enabled = false;
				p->dev = NULL;
				p->change |= DTV_XHCI_PORTSC_CSC;
				fake_post_port(f, s->port);
				return DTV_XHCI_CC_TRANSACTION;
			}
			n = len < it->report_desc_len ? len : it->report_desc_len;
			memcpy(data, it->report_desc, n);
			*actual = n;
			return DTV_XHCI_CC_SUCCESS;
		}
		return DTV_XHCI_CC_STALL;
	}
	if (type == 0x00u && req == DTV_USB_REQ_SET_CONFIGURATION) {
		if (d->configured) {
			fake_strict(f, "SET_CONFIGURATION twice on one device");
			return DTV_XHCI_CC_STALL;
		}
		d->configured = true;
		return DTV_XHCI_CC_SUCCESS;
	}
	if (type == 0x21u && req == DTV_HID_REQ_SET_PROTOCOL) {
		return d->stall_set_protocol ? DTV_XHCI_CC_STALL : DTV_XHCI_CC_SUCCESS;
	}
	if (type == 0x21u && req == DTV_HID_REQ_SET_IDLE) {
		return d->stall_set_idle ? DTV_XHCI_CC_STALL : DTV_XHCI_CC_SUCCESS;
	}
	return DTV_XHCI_CC_STALL;
}

static void fake_log_req(struct fake *f, const uint8_t su[8], uint32_t cc, uint32_t actual)
{
	struct fake_req_rec *r;

	if (f->nreqs < FAKE_MAX_REQS) {
		r = &f->reqs[f->nreqs++];
		r->type = su[0];
		r->req = su[1];
		r->value = (uint16_t)(su[2] | ((uint16_t)su[3] << 8));
		r->index = (uint16_t)(su[4] | ((uint16_t)su[5] << 8));
		r->length = (uint16_t)(su[6] | ((uint16_t)su[7] << 8));
		r->cc = cc;
		r->actual = actual;
	}
	fake_trace(f, "REQ %02x/%02x value %04x index %04x len %u -> cc %u actual %u", su[0], su[1],
		   (unsigned)(su[2] | ((uint16_t)su[3] << 8)),
		   (unsigned)(su[4] | ((uint16_t)su[5] << 8)),
		   (unsigned)(su[6] | ((uint16_t)su[7] << 8)), cc, actual);
}

/* ---- Ring walks -------------------------------------------------------------------------- */

/* Follow a Link TRB; returns the new dequeue address. */
static uint64_t fake_ring_link(struct fake_ep *ep, const uint32_t *t)
{
	uint64_t target = (uint64_t)t[0] | ((uint64_t)t[1] << 32);

	if ((t[3] & DTV_XHCI_TRB_TC) != 0u) {
		ep->cycle ^= 1u;
	}
	return target;
}

/*
 * EP0 of a slot, rung: run one control transfer (setup, optional data, status) of the
 * scripted device and post its events, in ring order.
 */
static void fake_pump_ep0(struct fake *f, uint32_t slot_id)
{
	struct fake_slot *s = &f->slots[slot_id];
	struct fake_ep *ep = &s->ep[1];
	uint8_t su[8];
	bool have_su = false;
	bool data_done = false;
	uint32_t guard = 0;

	if (!s->enabled) {
		fake_strict(f, "EP0 doorbell on a disabled slot %u", slot_id);
		return;
	}
	if (!s->addressed || !ep->valid) {
		fake_strict(f, "EP0 doorbell on a slot not addressed");
		return;
	}
	if (ep->halted) {
		fake_strict(f, "EP0 doorbell on a halted endpoint");
		return;
	}
	for (;;) {
		uint64_t at = ep->deq;
		uint32_t *t = F_TRB(at);
		uint32_t type;

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != ep->cycle) {
			break;
		}
		type = DTV_XHCI_TRB_GET_TYPE(t[3]);
		if (type == DTV_XHCI_TRB_LINK) {
			ep->deq = fake_ring_link(ep, t);
			continue;
		}
		if (++guard > FAKE_RING_GUARD) {
			fake_strict(f, "the EP0 ring walk does not stop");
			return;
		}
		if (type == DTV_XHCI_TRB_SETUP) {
			memcpy(su, t, 8u); /* IDT: the request is the two first words */
			have_su = true;
			data_done = false;
			ep->deq += 16u;
			continue;
		}
		if (type == DTV_XHCI_TRB_DATA) {
			uint64_t buf = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
			uint32_t len = t[2] & 0x1ffffu;
			uint32_t actual = 0u;
			uint32_t cc;

			if (!have_su) {
				fake_strict(f, "a data stage without a setup stage");
				return;
			}
			cc = fake_dev_request(f, s, su, (uint8_t *)(uintptr_t)buf, len, &actual);
			fake_log_req(f, su, cc, actual);
			ep->deq += 16u;
			if (cc == DTV_XHCI_CC_SUCCESS) {
				fake_post_xfer(f, at,
					       actual == len ? DTV_XHCI_CC_SUCCESS
							     : DTV_XHCI_CC_SHORT_PACKET,
					       len - actual, slot_id, 1u);
				data_done = true;
				continue;
			}
			fake_post_xfer(f, at, cc, 0u, slot_id, 1u);
			if (cc == DTV_XHCI_CC_STALL) {
				ep->halted = true;
			}
			return; /* the transfer is over, one way or the other */
		}
		if (type == DTV_XHCI_TRB_STATUS) {
			uint32_t cc = DTV_XHCI_CC_SUCCESS;

			if (!data_done) {
				uint32_t actual = 0u;

				if (!have_su) {
					fake_strict(f, "a status stage without a setup stage");
					return;
				}
				cc = fake_dev_request(f, s, su, NULL, 0u, &actual);
				fake_log_req(f, su, cc, actual);
			}
			fake_post_xfer(f, at, cc, 0u, slot_id, 1u);
			if (cc == DTV_XHCI_CC_STALL) {
				ep->halted = true;
			}
			ep->deq += 16u;
			return; /* one control transfer per doorbell */
		}
		fake_strict(f, "TRB type %u on EP0", type);
		return;
	}
}

/* An interrupt IN endpoint, rung or fed: move the queued TRBs the device has data for. */
static void fake_pump_intr(struct fake *f, uint32_t slot_id, uint32_t dci)
{
	struct fake_slot *s = &f->slots[slot_id];
	struct fake_ep *ep;
	struct fake_ep_data *ed;
	uint32_t guard = 0;

	if (dci >= 32u) {
		fake_strict(f, "doorbell with dci %u", dci);
		return;
	}
	ep = &s->ep[dci];
	if (!s->enabled) {
		fake_strict(f, "doorbell on a disabled slot %u", slot_id);
		return;
	}
	if (!ep->valid) {
		fake_strict(f, "doorbell on endpoint %u never configured", dci);
		return;
	}
	if (ep->halted) {
		fake_strict(f, "doorbell on a halted endpoint %u", dci);
		return;
	}
	ed = s->dev != NULL ? fake_dev_ep(s->dev, (uint8_t)(0x80u | ((dci - 1u) / 2u))) : NULL;
	for (;;) {
		uint64_t at = ep->deq;
		uint32_t *t = F_TRB(at);
		uint32_t type;

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != ep->cycle) {
			break;
		}
		type = DTV_XHCI_TRB_GET_TYPE(t[3]);
		if (type == DTV_XHCI_TRB_LINK) {
			ep->deq = fake_ring_link(ep, t);
			continue;
		}
		if (type != DTV_XHCI_TRB_NORMAL) {
			fake_strict(f, "TRB type %u on an interrupt ring", type);
			return;
		}
		if (++guard > FAKE_RING_GUARD) {
			fake_strict(f, "the interrupt ring walk does not stop");
			return;
		}
		if (ed != NULL && ed->stall_cc != 0u) {
			uint32_t cc = ed->stall_cc;

			ed->stall_cc = 0u;
			fake_post_xfer(f, at, cc, 0u, slot_id, dci);
			ep->halted = true;
			ep->deq += 16u;
			return;
		}
		if (ed == NULL || ed->pending == 0u) {
			break; /* the TRB stays queued until the device has a report */
		}
		{
			uint64_t buf = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
			uint32_t len = t[2] & 0x1ffffu;
			uint32_t m = ed->report_len < len ? ed->report_len : len;

			memcpy((void *)(uintptr_t)buf, ed->report, m);
			ed->pending--;
			fake_post_xfer(f, at,
				       m == len ? DTV_XHCI_CC_SUCCESS : DTV_XHCI_CC_SHORT_PACKET,
				       len - m, slot_id, dci);
			ep->deq += 16u;
		}
	}
}

/* ---- Commands ---------------------------------------------------------------------------- */

static void fake_rec_cmd(struct fake *f, uint32_t type, uint32_t slot, uint32_t dci,
			 uint32_t entries, uint32_t cc)
{
	struct fake_cmd_rec *r;

	if (f->ncmds < FAKE_MAX_CMDS) {
		r = &f->cmds[f->ncmds++];
		r->type = type;
		r->slot = slot;
		r->dci = dci;
		r->entries = entries;
		r->cc = cc;
	}
}

static bool fake_slot_enabled(struct fake *f, uint32_t slot)
{
	return slot >= 1u && slot <= FAKE_MAX_SLOTS && f->slots[slot].enabled;
}

/* Address Device (X/§4.3.3): the input context carries the slot and EP0 contexts. */
static uint32_t fake_cmd_address(struct fake *f, uint32_t slot, uint64_t param)
{
	struct fake_slot *s = &f->slots[slot];
	uint32_t *icc = F_TRB(param);
	uint32_t add = icc[1];
	uint32_t *slot_ctx = icc + 8; /* 32-byte contexts: 8 words each */
	uint32_t *ep0 = icc + 16;
	uint32_t entries = (slot_ctx[0] >> 27) & 0x1fu;
	uint32_t port = (slot_ctx[1] >> 16) & 0xffu;
	uint32_t speed = (slot_ctx[0] >> 20) & 0xfu;
	uint64_t deq = (uint64_t)ep0[2] | ((uint64_t)ep0[3] << 32);

	fake_trace(f, "CMD AddressDevice slot %u port %u speed %u entries %u", slot, port, speed,
		   entries);
	if (!s->enabled) {
		fake_strict(f, "Address Device on a slot not enabled");
		return DTV_XHCI_CC_SLOT_NOT_ENABLED;
	}
	if (s->addressed) {
		fake_strict(f, "Address Device twice on slot %u", slot);
		return DTV_XHCI_CC_CONTEXT_STATE;
	}
	if ((add & 0x3u) != 0x3u) {
		fake_strict(f, "Address Device without A0 and A1");
		return DTV_XHCI_CC_PARAMETER;
	}
	if (entries < 1u) {
		fake_strict(f, "Address Device with Context Entries 0");
		return DTV_XHCI_CC_PARAMETER;
	}
	if (port < 1u || port > FAKE_MAX_PORTS || f->ports[port - 1u].dev == NULL) {
		fake_strict(f, "Address Device on a port with no device");
		return DTV_XHCI_CC_PARAMETER;
	}
	if (f->ports[port - 1u].addressed) {
		/* SET_ADDRESS goes to address 0, where this device is no longer (U/§9.4.6). */
		return DTV_XHCI_CC_TRANSACTION;
	}
	f->ports[port - 1u].addressed = true;
	s->addressed = true;
	s->port = port;
	s->speed = speed;
	s->dev = f->ports[port - 1u].dev;
	s->ep[1].valid = true;
	s->ep[1].type = DTV_XHCI_EP_TYPE_CONTROL;
	s->ep[1].deq = deq & ~(uint64_t)0xfu;
	s->ep[1].cycle = (uint32_t)(deq & 1u);
	s->ep[1].mps = (ep0[1] >> 16) & 0xffffu;
	s->ep[1].halted = false;
	return DTV_XHCI_CC_SUCCESS;
}

/*
 * Configure Endpoint (X/§4.6.6): strict on the two things a real controller refuses — an
 * endpoint already running being added again, and Context Entries below an endpoint that
 * stays running (X/§6.2.2).
 */
static uint32_t fake_cmd_configure(struct fake *f, uint32_t slot, uint64_t param)
{
	struct fake_slot *s = &f->slots[slot];
	uint32_t *icc = F_TRB(param);
	uint32_t drop = icc[0];
	uint32_t add = icc[1];
	uint32_t *slot_ctx = icc + 8;
	uint32_t entries = (slot_ctx[0] >> 27) & 0x1fu;
	uint32_t max_dci = 1u; /* EP0 always runs */
	uint32_t new_dci = 0u;
	uint32_t dci;

	if (!s->enabled || !s->addressed) {
		fake_strict(f, "Configure Endpoint on a slot not ready");
		fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, 0u, entries,
			     DTV_XHCI_CC_SLOT_NOT_ENABLED);
		fake_trace(f, "CMD ConfigureEp slot %u entries %u -> cc %u", slot, entries,
			   DTV_XHCI_CC_SLOT_NOT_ENABLED);
		return DTV_XHCI_CC_SLOT_NOT_ENABLED;
	}
	for (dci = 2u; dci < 32u; dci++) {
		bool running = s->ep[dci].valid && (drop & (1u << dci)) == 0u;
		bool added = (add & (1u << dci)) != 0u;

		if (added && s->ep[dci].valid && (drop & (1u << dci)) == 0u) {
			fake_strict(f, "endpoint dci %u configured twice on slot %u", dci, slot);
			fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, dci, entries,
				     DTV_XHCI_CC_CONTEXT_STATE);
			fake_trace(f, "CMD ConfigureEp slot %u dci %u entries %u -> cc %u", slot,
				   dci, entries, DTV_XHCI_CC_CONTEXT_STATE);
			return DTV_XHCI_CC_CONTEXT_STATE;
		}
		if ((running || added) && dci > max_dci) {
			max_dci = dci;
		}
		if (added) {
			new_dci = dci;
		}
	}
	fake_trace(f, "CMD ConfigureEp slot %u dci %u entries %u", slot, new_dci, entries);
	if (entries < max_dci) {
		fake_strict(f,
			    "Configure Endpoint with Context Entries %u below the running dci %u",
			    entries, max_dci);
		fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, new_dci, entries,
			     DTV_XHCI_CC_CONTEXT_STATE);
		return DTV_XHCI_CC_CONTEXT_STATE;
	}
	for (dci = 2u; dci < 32u; dci++) {
		if ((drop & (1u << dci)) != 0u) {
			s->ep[dci].valid = false;
		}
		if ((add & (1u << dci)) != 0u) {
			uint32_t *e = icc + 8u * (dci + 1u);
			uint64_t deq = (uint64_t)e[2] | ((uint64_t)e[3] << 32);

			s->ep[dci].valid = true;
			s->ep[dci].type = (e[1] >> 3) & 0x7u;
			s->ep[dci].deq = deq & ~(uint64_t)0xfu;
			s->ep[dci].cycle = (uint32_t)(deq & 1u);
			s->ep[dci].mps = (e[1] >> 16) & 0xffffu;
			s->ep[dci].halted = false;
		}
	}
	fake_rec_cmd(f, DTV_XHCI_TRB_CONFIGURE_EP, slot, new_dci, entries, DTV_XHCI_CC_SUCCESS);
	return DTV_XHCI_CC_SUCCESS;
}

static void fake_exec_cmd(struct fake *f, uint64_t at, const uint32_t *t)
{
	uint32_t w3 = t[3];
	uint32_t type = DTV_XHCI_TRB_GET_TYPE(w3);
	uint32_t slot = (w3 >> 24) & 0xffu;
	uint32_t dci = (w3 >> 16) & 0x1fu;
	uint64_t param = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
	uint32_t cc = DTV_XHCI_CC_SUCCESS;
	uint32_t completion_slot = slot;

	switch (type) {
	case DTV_XHCI_TRB_ENABLE_SLOT: {
		uint32_t id;

		for (id = 1u; id <= FAKE_MAX_SLOTS; id++) {
			if (!f->slots[id].enabled) {
				break;
			}
		}
		if (id > FAKE_MAX_SLOTS) {
			cc = DTV_XHCI_CC_NO_SLOTS;
			completion_slot = 0u;
		} else {
			memset(&f->slots[id], 0, sizeof(f->slots[id]));
			f->slots[id].enabled = true;
			completion_slot = id;
		}
		fake_trace(f, "CMD EnableSlot -> slot %u cc %u", completion_slot, cc);
		fake_rec_cmd(f, type, completion_slot, 0u, 0u, cc);
		break;
	}
	case DTV_XHCI_TRB_DISABLE_SLOT:
		fake_trace(f, "CMD DisableSlot slot %u", slot);
		if (!fake_slot_enabled(f, slot)) {
			fake_strict(f, "Disable Slot on a slot not enabled (%u)", slot);
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else {
			memset(&f->slots[slot], 0, sizeof(f->slots[slot]));
		}
		fake_rec_cmd(f, type, slot, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_ADDRESS_DEVICE:
		cc = fake_cmd_address(f, slot, param);
		fake_rec_cmd(f, type, slot, 0u, 0u, cc);
		break;
	case DTV_XHCI_TRB_CONFIGURE_EP:
		cc = fake_cmd_configure(f, slot, param);
		break;
	case DTV_XHCI_TRB_EVALUATE_CTX: {
		struct fake_slot *s = &f->slots[slot];
		uint32_t *icc = F_TRB(param);

		fake_trace(f, "CMD EvaluateCtx slot %u add 0x%x", slot, icc[1]);
		if (!s->enabled || !s->addressed) {
			fake_strict(f, "Evaluate Context on a slot not ready");
			cc = DTV_XHCI_CC_SLOT_NOT_ENABLED;
		} else if ((icc[1] & (1u << 1)) != 0u) {
			s->ep[1].mps = (icc[17] >> 16) & 0xffffu;
		}
		fake_rec_cmd(f, type, slot, 0u, 0u, cc);
		break;
	}
	case DTV_XHCI_TRB_RESET_EP:
		fake_trace(f, "CMD ResetEp slot %u dci %u", slot, dci);
		if (!fake_slot_enabled(f, slot) || !f->slots[slot].ep[dci].valid) {
			fake_strict(f, "Reset Endpoint on an endpoint not configured");
			cc = DTV_XHCI_CC_CONTEXT_STATE;
		} else {
			f->slots[slot].ep[dci].halted = false;
		}
		fake_rec_cmd(f, type, slot, dci, 0u, cc);
		break;
	case DTV_XHCI_TRB_SET_TR_DEQ:
		fake_trace(f, "CMD SetTrDeq slot %u dci %u", slot, dci);
		if (!fake_slot_enabled(f, slot) || !f->slots[slot].ep[dci].valid) {
			fake_strict(f, "Set TR Dequeue on an endpoint not configured");
			cc = DTV_XHCI_CC_CONTEXT_STATE;
		} else {
			f->slots[slot].ep[dci].deq = param & ~(uint64_t)0xfu;
			f->slots[slot].ep[dci].cycle = (uint32_t)(param & 1u);
		}
		fake_rec_cmd(f, type, slot, dci, 0u, cc);
		break;
	case DTV_XHCI_TRB_NOOP_CMD:
		fake_trace(f, "CMD NoOp");
		fake_rec_cmd(f, type, 0u, 0u, 0u, cc);
		break;
	default:
		fake_strict(f, "unknown command type %u", type);
		cc = DTV_XHCI_CC_TRB;
		fake_rec_cmd(f, type, slot, 0u, 0u, cc);
		break;
	}
	fake_post_cmd(f, at, cc, completion_slot);
}

static void fake_pump_cmd(struct fake *f)
{
	uint32_t guard = 0;

	for (;;) {
		uint32_t *t = F_TRB(f->cmd_deq);
		uint32_t type;

		if ((t[3] & DTV_XHCI_TRB_CYCLE) != f->cmd_cycle) {
			break;
		}
		type = DTV_XHCI_TRB_GET_TYPE(t[3]);
		if (type == DTV_XHCI_TRB_LINK) {
			uint64_t target = (uint64_t)t[0] | ((uint64_t)t[1] << 32);

			if ((t[3] & DTV_XHCI_TRB_TC) != 0u) {
				f->cmd_cycle ^= 1u;
			}
			f->cmd_deq = target;
			continue;
		}
		if (++guard > FAKE_RING_GUARD) {
			fake_strict(f, "the command ring walk does not stop");
			return;
		}
		fake_exec_cmd(f, f->cmd_deq, t);
		f->cmd_deq += 16u;
	}
}

/* ---- Registers --------------------------------------------------------------------------- */

static uint32_t fake_portsc(struct fake *f, uint32_t port)
{
	struct fake_port *p = &f->ports[port - 1u];
	uint32_t v = DTV_XHCI_PORTSC_PP;

	if (p->connected) {
		v |= DTV_XHCI_PORTSC_CCS;
	}
	if (p->enabled) {
		v |= DTV_XHCI_PORTSC_PED;
	}
	v |= (p->speed & 0xfu) << 10;
	v |= p->change;
	return v;
}

static bool fake_portsc_off(uint32_t off, uint32_t *port_out)
{
	if (off >= FAKE_OP_BASE + 0x400u && off < FAKE_OP_BASE + 0x400u + 0x10u * FAKE_MAX_PORTS &&
	    (off - FAKE_OP_BASE - 0x400u) % 0x10u == 0u) {
		*port_out = (off - FAKE_OP_BASE - 0x400u) / 0x10u + 1u;
		return true;
	}
	return false;
}

static uint32_t fake_rd32(void *ctx, uint32_t off)
{
	struct fake *f = ctx;
	uint32_t port;

	if (off >= FAKE_REG_WORDS * 4u) {
		fake_strict(f, "register read beyond the file (0x%x)", off);
		return 0xffffffffu;
	}
	if (fake_portsc_off(off, &port)) {
		return fake_portsc(f, port);
	}
	return f->regs[off / 4u];
}

static void fake_wr32(void *ctx, uint32_t off, uint32_t val)
{
	struct fake *f = ctx;
	uint32_t port;

	if (off >= FAKE_REG_WORDS * 4u) {
		fake_strict(f, "register write beyond the file (0x%x)", off);
		return;
	}
	/* The doorbell array: slot 0 is the host's, the others name a DCI (X/§5.6). */
	if (off >= FAKE_DB_BASE && off < FAKE_DB_BASE + 4u * (FAKE_MAX_SLOTS + 1u)) {
		uint32_t slot = (off - FAKE_DB_BASE) / 4u;
		uint32_t target = val & 0xffu;

		fake_trace(f, "DB slot %u target %u", slot, target);
		if (slot == 0u) {
			fake_pump_cmd(f);
		} else if (target == 1u) {
			fake_pump_ep0(f, slot);
		} else {
			fake_pump_intr(f, slot, target);
		}
		return;
	}
	if (off == FAKE_OP_BASE + DTV_XHCI_USBCMD) {
		if ((val & DTV_XHCI_CMD_HCRST) != 0u) {
			/* A reset completes at once: halted, the bit clears itself. */
			memset(f->slots, 0, sizeof(f->slots));
			f->cmd_deq = 0u;
			f->event_base = 0u;
			f->regs[off / 4u] = 0u;
			f->regs[(FAKE_OP_BASE + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;
			fake_trace(f, "RST");
			return;
		}
		f->regs[off / 4u] = val;
		if ((val & DTV_XHCI_CMD_RS) != 0u) {
			f->regs[(FAKE_OP_BASE + DTV_XHCI_USBSTS) / 4u] &= ~DTV_XHCI_STS_HCH;
		} else {
			f->regs[(FAKE_OP_BASE + DTV_XHCI_USBSTS) / 4u] |= DTV_XHCI_STS_HCH;
		}
		return;
	}
	if (off == FAKE_OP_BASE + DTV_XHCI_CRCR_LO) {
		f->crcr_lo = val;
		f->regs[off / 4u] = val;
		return;
	}
	if (off == FAKE_OP_BASE + DTV_XHCI_CRCR_HI) {
		f->cmd_deq = ((uint64_t)val << 32) | (f->crcr_lo & ~0x3fu);
		f->cmd_cycle = f->crcr_lo & 1u;
		f->regs[off / 4u] = val;
		fake_trace(f, "CRCR cycle %u", f->cmd_cycle);
		return;
	}
	if (off == FAKE_IR + DTV_XHCI_ERSTBA_LO) {
		f->erstba_lo = val;
		f->regs[off / 4u] = val;
		return;
	}
	if (off == FAKE_IR + DTV_XHCI_ERSTBA_HI) {
		uint64_t erst = ((uint64_t)val << 32) | (f->erstba_lo & ~0x3fu);
		uint32_t *e = F_TRB(erst);

		f->event_base = (uint64_t)e[0] | ((uint64_t)e[1] << 32);
		f->event_size = e[2];
		f->ev_enq = 0u;
		f->ev_cycle = 1u;
		f->regs[off / 4u] = val;
		fake_trace(f, "ERSTBA ring size %u", f->event_size);
		return;
	}
	if (fake_portsc_off(off, &port)) {
		struct fake_port *p = &f->ports[port - 1u];

		if ((val & DTV_XHCI_PORTSC_PR) != 0u) {
			/* A port reset completes at once: enabled, PRC changed. */
			p->enabled = true;
			p->addressed = false;
			p->resets++;
			p->change |= DTV_XHCI_PORTSC_PRC;
			fake_trace(f, "PORT %u reset", port);
		}
		/* The change bits are RW1CS: a written 1 acknowledges them. */
		p->change &= ~(val & DTV_XHCI_PORTSC_CHANGE);
		if ((val & DTV_XHCI_PORTSC_PED) != 0u) {
			p->enabled = false;
		}
		return;
	}
	f->regs[off / 4u] = val;
}

/* ---- The ops ----------------------------------------------------------------------------- */

static void *fake_dma_alloc(void *ctx, size_t size, size_t align, uint64_t *bus)
{
	struct fake *f = ctx;
	void *p = NULL;

	if (posix_memalign(&p, align, size) != 0) {
		return NULL;
	}
	memset(p, 0, size);
	f->allocs_outstanding++;
	f->allocs_total++;
	*bus = (uint64_t)(uintptr_t)p;
	return p;
}

static void fake_dma_free(void *ctx, void *va, size_t size)
{
	struct fake *f = ctx;

	(void)size;
	f->allocs_outstanding--;
	free(va);
}

static void fake_to_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len; /* host memory is coherent */
}

static void fake_from_device(void *ctx, const void *va, size_t len)
{
	(void)ctx;
	(void)va;
	(void)len;
}

static void fake_delay_us(void *ctx, uint32_t us)
{
	struct fake *f = ctx;

	f->clock_us += us;
}

static uint64_t fake_now_us(void *ctx)
{
	struct fake *f = ctx;

	return f->clock_us;
}

static void fake_log(void *ctx, const char *fmt, ...)
{
	struct fake *f = ctx;
	char buf[512];
	va_list ap;
	size_t used;
	size_t n;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	used = strlen(f->log_text);
	n = strlen(buf);
	if (used + n + 1u < FAKE_LOG_SIZE) {
		memcpy(f->log_text + used, buf, n + 1u);
	}
	/* one trace line per log line, without its newline */
	while (n > 0u && (buf[n - 1u] == '\n' || buf[n - 1u] == '\r')) {
		buf[--n] = '\0';
	}
	fake_trace(f, "LOG %s", buf);
}

static const struct dtv_xhci_ops fake_ops = {
    .rd32 = fake_rd32,
    .wr32 = fake_wr32,
    .dma_alloc = fake_dma_alloc,
    .dma_free = fake_dma_free,
    .dma_to_device = fake_to_device,
    .dma_from_device = fake_from_device,
    .delay_us = fake_delay_us,
    .now_us = fake_now_us,
    .log = fake_log,
};

/* ---- Scenario helpers --------------------------------------------------------------------- */

struct host {
	struct fake f;
	struct dtv_xhci x;
};

static void host_report_cb(void *ctx, uint32_t unit, const uint8_t *report, uint32_t len)
{
	struct fake *f = ctx;

	if (g_nreports < FAKE_MAX_REPORTS) {
		g_reports[g_nreports].unit = unit;
		g_reports[g_nreports].len = len;
		memcpy(g_reports[g_nreports].data, report, len > 64u ? 64u : len);
		g_nreports++;
	}
	fake_trace(f, "REPORT unit %u len %u", unit, len);
}

static void fake_init(struct fake *f)
{
	memset(f, 0, sizeof(*f));
	f->regs[0x00 / 4u] = FAKE_OP_BASE | (0x0100u << 16); /* CAPLENGTH, xHCI 1.00 */
	f->regs[0x04 / 4u] = (FAKE_MAX_PORTS << 24) | FAKE_MAX_SLOTS;
	f->regs[0x08 / 4u] = 0u;		 /* no scratchpads */
	f->regs[0x10 / 4u] = DTV_XHCI_HCC1_AC64; /* 32-byte contexts */
	f->regs[0x14 / 4u] = FAKE_DB_BASE;
	f->regs[0x18 / 4u] = FAKE_RT_BASE;
	f->regs[(FAKE_OP_BASE + DTV_XHCI_USBSTS) / 4u] = DTV_XHCI_STS_HCH;
	f->regs[(FAKE_OP_BASE + DTV_XHCI_PAGESIZE) / 4u] = 1u; /* 4 KiB pages */
}

static void host_init(struct host *h)
{
	memset(h, 0, sizeof(*h));
	fake_init(&h->f);
	g_nreports = 0u;
	memset(g_reports, 0, sizeof(g_reports));
}

static int host_start(struct host *h)
{
	int rc = dtv_xhci_start(&h->x, &fake_ops, &h->f, false);

	if (rc == DTV_XHCI_OK) {
		h->x.hid_report = host_report_cb;
		h->x.hid_report_ctx = &h->f;
	}
	return rc;
}

/* Connect a device: a fresh device, a connect change, a port event. */
static void fake_connect(struct fake *f, uint32_t port, struct fake_dev *d)
{
	struct fake_port *p = &f->ports[port - 1u];
	uint32_t i;

	p->connected = true;
	p->enabled = d->speed >= DTV_XHCI_SPEED_SUPER; /* a USB3 port enables itself */
	p->speed = d->speed;
	p->addressed = false;
	p->dev = d;
	p->change |= DTV_XHCI_PORTSC_CSC;
	d->configured = false;
	for (i = 0; i < d->ep_count; i++) {
		d->ep[i].pending = 0u;
		d->ep[i].stall_cc = 0u;
	}
	fake_trace(f, "PORT %u connect speed %u", port, d->speed);
	fake_post_port(f, port);
}

#ifndef DTV_XHCI_HOST_LEGACY
static void fake_disconnect(struct fake *f, uint32_t port)
{
	struct fake_port *p = &f->ports[port - 1u];

	p->connected = false;
	p->enabled = false;
	p->dev = NULL;
	p->change |= DTV_XHCI_PORTSC_CSC;
	fake_trace(f, "PORT %u disconnect", port);
	fake_post_port(f, port);
}

#endif /* !DTV_XHCI_HOST_LEGACY */

/* The endpoint of a device, as the controller knows it: its slot and DCI. */
static bool fake_find_ep(struct fake *f, struct fake_dev *d, uint8_t ep_addr, uint32_t *slot_out,
			 uint32_t *dci_out)
{
	uint32_t dci = 2u * (ep_addr & 0x0fu) + 1u;
	uint32_t id;

	for (id = 1u; id <= FAKE_MAX_SLOTS; id++) {
		if (f->slots[id].enabled && f->slots[id].dev == d && f->slots[id].ep[dci].valid) {
			*slot_out = id;
			*dci_out = dci;
			return true;
		}
	}
	return false;
}

/* The device has reports: the controller moves the queued TRBs now. */
static void fake_feed(struct fake *f, struct fake_dev *d, uint8_t ep_addr, const uint8_t *report,
		      uint32_t len, uint32_t count)
{
	struct fake_ep_data *ed = fake_dev_ep(d, ep_addr);
	uint32_t slot;
	uint32_t dci;

	if (ed == NULL) {
		fake_strict(f, "feed on endpoint 0x%02x the device does not have", ep_addr);
		return;
	}
	memcpy(ed->report, report, len > 64u ? 64u : len);
	ed->report_len = len > 64u ? 64u : len;
	ed->pending += count;
	fake_trace(f, "FEED ep 0x%02x len %u count %u", ep_addr, len, count);
	if (!fake_find_ep(f, d, ep_addr, &slot, &dci)) {
		fake_strict(f, "feed on endpoint 0x%02x not configured", ep_addr);
		return;
	}
	fake_pump_intr(f, slot, dci);
}

/* Inject a completion code on the next TRB of an endpoint (a halt, for recover). */
#ifndef DTV_XHCI_HOST_LEGACY
static void fake_inject_cc(struct fake *f, struct fake_dev *d, uint8_t ep_addr, uint32_t cc)
{
	struct fake_ep_data *ed = fake_dev_ep(d, ep_addr);
	uint32_t slot;
	uint32_t dci;

	if (ed == NULL || !fake_find_ep(f, d, ep_addr, &slot, &dci)) {
		fake_strict(f, "inject on endpoint 0x%02x not configured", ep_addr);
		return;
	}
	ed->stall_cc = cc;
	fake_trace(f, "INJECT ep 0x%02x cc %u", ep_addr, cc);
	fake_pump_intr(f, slot, dci);
}

#endif /* !DTV_XHCI_HOST_LEGACY */

/* Bind units until attach_hid stops returning OK, as DtvXHCI.cpp does. */
static uint32_t host_attach_all(struct host *h)
{
	uint32_t bound = 0u;
	uint32_t unit = 0u;

	while (bound < DTV_XHCI_HID_MAX && dtv_xhci_attach_hid(&h->x, &unit) == DTV_XHCI_OK) {
		bound++;
	}
	return bound;
}

#ifndef DTV_XHCI_HOST_LEGACY
static uint32_t fake_count_cmd(struct fake *f, uint32_t type)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->ncmds; i++) {
		if (f->cmds[i].type == type) {
			n++;
		}
	}
	return n;
}

static uint32_t fake_count_cmd_dci(struct fake *f, uint32_t type, uint32_t dci)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->ncmds; i++) {
		if (f->cmds[i].type == type && f->cmds[i].dci == dci) {
			n++;
		}
	}
	return n;
}

/* The Context Entries of the index-th Configure Endpoint command. */
static uint32_t fake_configure_entries(struct fake *f, uint32_t index)
{
	uint32_t i;

	for (i = 0; i < f->ncmds; i++) {
		if (f->cmds[i].type == DTV_XHCI_TRB_CONFIGURE_EP) {
			if (index == 0u) {
				return f->cmds[i].entries;
			}
			index--;
		}
	}
	return 0u;
}

static uint32_t fake_count_req(struct fake *f, uint8_t type, uint8_t req)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->nreqs; i++) {
		if (f->reqs[i].type == type && f->reqs[i].req == req) {
			n++;
		}
	}
	return n;
}

/* GET_DESCRIPTOR of a report descriptor, to one interface number. */
static uint32_t fake_count_report_req(struct fake *f, uint8_t iface)
{
	uint32_t i;
	uint32_t n = 0u;

	for (i = 0; i < f->nreqs; i++) {
		if (f->reqs[i].type == 0x81u && f->reqs[i].req == DTV_USB_REQ_GET_DESCRIPTOR &&
		    (f->reqs[i].value >> 8) == DTV_USB_DT_HID_REPORT &&
		    (f->reqs[i].index & 0xffu) == iface) {
			n++;
		}
	}
	return n;
}

static uint32_t fake_log_count(struct fake *f, const char *needle)
{
	uint32_t n = 0u;
	const char *p = f->log_text;
	size_t len = strlen(needle);

	while ((p = strstr(p, needle)) != NULL) {
		n++;
		p += len;
	}
	return n;
}

#endif /* !DTV_XHCI_HOST_LEGACY */

/* ---- Configuration descriptor builder ------------------------------------------------------ */

struct cfg_builder {
	uint8_t buf[DTV_XHCI_CTRL_BUF];
	uint32_t len;
	uint32_t ifaces;
};

static void cfg_begin(struct cfg_builder *b, uint8_t config_value)
{
	memset(b, 0, sizeof(*b));
	b->buf[0] = 9u;
	b->buf[1] = DTV_USB_DT_CONFIG;
	b->buf[5] = config_value;
	b->buf[7] = 0x80u; /* bus powered */
	b->buf[8] = 50u;
	b->len = 9u;
}

static void cfg_put(struct cfg_builder *b, const uint8_t *desc, uint32_t len)
{
	memcpy(b->buf + b->len, desc, len);
	b->len += len;
}

/* A HID interface: interface descriptor, HID descriptor, one interrupt IN endpoint. */
static void cfg_hid_iface(struct cfg_builder *b, uint8_t number, uint8_t alt, uint8_t subclass,
			  uint8_t protocol, uint16_t report_len, uint8_t ep_addr, uint16_t ep_mps,
			  uint8_t ep_interval)
{
	uint8_t d[9u + 9u + 7u];
	uint8_t *p = d;

	*p++ = 9u;
	*p++ = DTV_USB_DT_INTERFACE;
	*p++ = number;
	*p++ = alt;
	*p++ = 1u; /* one endpoint */
	*p++ = DTV_USB_CLASS_HID;
	*p++ = subclass;
	*p++ = protocol;
	*p++ = 0u;
	*p++ = 9u;
	*p++ = DTV_USB_DT_HID;
	*p++ = 0x11u;
	*p++ = 0x01u; /* HID 1.11 */
	*p++ = 0u;    /* country */
	*p++ = 1u;    /* one descriptor follows */
	*p++ = DTV_USB_DT_HID_REPORT;
	*p++ = (uint8_t)(report_len & 0xffu);
	*p++ = (uint8_t)(report_len >> 8);
	*p++ = 7u;
	*p++ = DTV_USB_DT_ENDPOINT;
	*p++ = ep_addr;
	*p++ = 3u; /* interrupt */
	*p++ = (uint8_t)(ep_mps & 0xffu);
	*p++ = (uint8_t)(ep_mps >> 8);
	*p++ = ep_interval;
	cfg_put(b, d, (uint32_t)(p - d));
	if (alt == 0u) {
		b->ifaces++;
	}
}

#ifndef DTV_XHCI_HOST_LEGACY
static void cfg_vendor_iface(struct cfg_builder *b, uint8_t number)
{
	uint8_t d[9] = {9u, DTV_USB_DT_INTERFACE, number, 0u, 0u, 0xffu, 0u, 0u, 0u};

	cfg_put(b, d, 9u);
	b->ifaces++;
}

#endif /* !DTV_XHCI_HOST_LEGACY */

static void cfg_end(struct cfg_builder *b)
{
	b->buf[2] = (uint8_t)(b->len & 0xffu);
	b->buf[3] = (uint8_t)(b->len >> 8);
	b->buf[4] = (uint8_t)b->ifaces;
}

static void fake_dev_init(struct fake_dev *d, uint32_t speed, uint16_t vid, uint16_t pid,
			  const uint8_t *cfg, uint32_t cfg_len)
{
	memset(d, 0, sizeof(*d));
	d->speed = speed;
	d->vid = vid;
	d->pid = pid;
	d->ep0_mps = 8u;
	memcpy(d->cfg_buf, cfg, cfg_len);
	d->cfg = d->cfg_buf;
	d->cfg_len = cfg_len;
}

static void fake_dev_iface_add(struct fake_dev *d, uint8_t number, const uint8_t *desc,
			       uint32_t len)
{
	struct fake_iface *it = &d->iface[d->iface_count++];

	it->number = number;
	it->report_desc = desc;
	it->report_desc_len = len;
}

static void fake_dev_ep_add(struct fake_dev *d, uint8_t ep_addr)
{
	d->ep[d->ep_count++].ep_addr = ep_addr;
}

/* ---- Parser cases (no controller) ---------------------------------------------------------- */

#ifndef DTV_XHCI_HOST_LEGACY
static bool hid_desc_same(const struct dtv_xhci_hid_desc *a, const struct dtv_xhci_hid_desc *b)
{
	return a->config_value == b->config_value && a->interface == b->interface &&
	       a->subclass == b->subclass && a->protocol == b->protocol &&
	       a->report_desc_len == b->report_desc_len && a->ep_addr == b->ep_addr &&
	       a->ep_mult == b->ep_mult && a->ep_mps == b->ep_mps &&
	       a->ep_interval == b->ep_interval;
}

/* Walk every HID interface of a blob, in order; each step must make progress. */
static uint32_t walk_hid(const uint8_t *cfg, size_t len, struct dtv_xhci_hid_desc *out,
			 uint32_t max)
{
	struct dtv_xhci_hid_desc cur;
	struct dtv_xhci_hid_desc next;
	uint32_t n = 0u;

	if (dtv_xhci_find_hid(cfg, len, &cur) != DTV_XHCI_OK) {
		return 0u;
	}
	for (;;) {
		if (n >= max) {
			break;
		}
		out[n++] = cur;
		if (dtv_xhci_find_hid_next(cfg, len, &cur, &next) != DTV_XHCI_OK) {
			break;
		}
		CHECK(next.next_off > cur.next_off); /* the walk makes progress, never loops */
		cur = next;
	}
	return n;
}
#endif

static void test_parser_one(void)
{
	struct cfg_builder b;
	struct dtv_xhci_hid_desc d;

	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_end(&b);
	CHECK(dtv_xhci_find_hid(b.buf, b.len, &d) == DTV_XHCI_OK);
	CHECK(d.interface == 0u && d.ep_addr == 0x81u && d.report_desc_len == 8u);
	CHECK(d.subclass == 1u && d.protocol == 1u && d.ep_mps == 8u && d.ep_interval == 10u);
	CHECK(d.config_value == 1u);
#ifndef DTV_XHCI_HOST_LEGACY
	{
		struct dtv_xhci_hid_desc n;

		CHECK(dtv_xhci_find_hid_next(b.buf, b.len, &d, &n) == DTV_XHCI_ENOTSUP);
	}
#endif
	/* not a configuration descriptor */
	CHECK(dtv_xhci_find_hid(b.buf, 8u, &d) == DTV_XHCI_ENOTSUP);
	CHECK(dtv_xhci_find_hid(NULL, b.len, &d) == DTV_XHCI_ENOTSUP);
}

#ifndef DTV_XHCI_HOST_LEGACY
static void test_parser_walk(void)
{
	struct cfg_builder b;
	struct dtv_xhci_hid_desc w[8];
	uint32_t n;

	/* two interfaces, and the numbers need not grow: the walk is by position */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 5u, 0u, 1u, 1u, 8u, 0x82u, 8u, 10u);
	cfg_hid_iface(&b, 2u, 0u, 1u, 2u, 3u, 0x81u, 8u, 8u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 2u);
	CHECK(w[0].interface == 5u && w[0].ep_addr == 0x82u);
	CHECK(w[1].interface == 2u && w[1].ep_addr == 0x81u);
	CHECK(w[1].protocol == 2u && w[1].report_desc_len == 3u);

	/* three interfaces */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_hid_iface(&b, 2u, 0u, 0u, 0u, 4u, 0x83u, 4u, 6u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 3u);
	CHECK(w[0].interface == 0u && w[1].interface == 1u && w[2].interface == 2u);
	CHECK(w[2].subclass == 0u && w[2].ep_mps == 4u);

	/* a vendor interface in between is skipped */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_vendor_iface(&b, 1u);
	cfg_hid_iface(&b, 2u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 2u);
	CHECK(w[0].interface == 0u && w[1].interface == 2u);

	/* alternate settings other than 0 are skipped */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_hid_iface(&b, 0u, 1u, 1u, 1u, 8u, 0x83u, 8u, 10u); /* alt 1: not a candidate */
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 2u);
	CHECK(w[0].interface == 0u && w[0].ep_addr == 0x81u);
	CHECK(w[1].interface == 1u && w[1].ep_addr == 0x82u);

	/* an interface with no interrupt IN endpoint is skipped, the walk goes on */
	cfg_begin(&b, 1u);
	{
		uint8_t noep[18] = {9u,
				    DTV_USB_DT_INTERFACE,
				    0u,
				    0u,
				    0u,
				    DTV_USB_CLASS_HID,
				    1u,
				    1u,
				    0u,
				    9u,
				    DTV_USB_DT_HID,
				    0x11u,
				    0x01u,
				    0u,
				    1u,
				    DTV_USB_DT_HID_REPORT,
				    8u,
				    0u};

		cfg_put(&b, noep, sizeof(noep));
		b.ifaces++;
	}
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 1u);
	CHECK(w[0].interface == 1u);

	/* an interface with no report descriptor is skipped too */
	cfg_begin(&b, 1u);
	{
		uint8_t norep[18] = {9u,
				     DTV_USB_DT_INTERFACE,
				     0u,
				     0u,
				     1u,
				     DTV_USB_CLASS_HID,
				     1u,
				     1u,
				     0u,
				     9u,
				     DTV_USB_DT_HID,
				     0x11u,
				     0x01u,
				     0u,
				     0u,
				     0u,
				     0u,
				     0u}; /* bNumDescriptors 0 */
		uint8_t ep[7] = {7u, DTV_USB_DT_ENDPOINT, 0x81u, 3u, 8u, 0u, 10u};

		cfg_put(&b, norep, sizeof(norep));
		cfg_put(&b, ep, sizeof(ep));
		b.ifaces++;
	}
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 1u);
	CHECK(w[0].interface == 1u);
}

static void test_parser_cut(void)
{
	struct cfg_builder b;
	struct dtv_xhci_hid_desc full[8];
	struct dtv_xhci_hid_desc cut[8];
	uint32_t nfull;
	uint32_t L;

	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_vendor_iface(&b, 1u);
	cfg_hid_iface(&b, 2u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_hid_iface(&b, 3u, 0u, 0u, 0u, 4u, 0x83u, 4u, 6u);
	cfg_end(&b);
	nfull = walk_hid(b.buf, b.len, full, 8u);
	CHECK(nfull == 3u);
	/* A cut at every length: no crash, and the result is a prefix of the whole walk —
	 * a cut can only take interfaces away, never add or change one. */
	for (L = 0u; L <= b.len; L++) {
		uint32_t ncut = walk_hid(b.buf, L, cut, 8u);
		uint32_t i;

		CHECK(ncut <= nfull);
		for (i = 0u; i < ncut; i++) {
			CHECK(hid_desc_same(&cut[i], &full[i]));
			CHECK(cut[i].next_off <= L); /* no result beyond the cut */
		}
	}
}

static void test_parser_malformed(void)
{
	struct cfg_builder b;
	struct dtv_xhci_hid_desc w[8];
	uint32_t n;
	uint8_t bad[2] = {1u, 0xffu}; /* bLength 1: malformed, the walk must stop */

	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_put(&b, bad, sizeof(bad));
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_end(&b);
	n = walk_hid(b.buf, b.len, w, 8u);
	CHECK(n == 1u); /* the first interface, then the walk stops: no loop, no overrun */
	CHECK(w[0].interface == 0u);
}
#endif /* !DTV_XHCI_HOST_LEGACY */

/* ---- Controller scenarios ------------------------------------------------------------------ */

static const uint8_t kb_desc[8] = {0x05u, 0x01u, 0x09u, 0x06u, 0xa1u, 0x01u, 0xc0u, 0x00u};
static const uint8_t kb_report[8] = {0u, 0u, 4u, 0u, 0u, 0u, 0u, 0u};
#ifndef DTV_XHCI_HOST_LEGACY
static const uint8_t mouse_desc[3] = {0x05u, 0x01u, 0x09u};
static const uint8_t mouse_report[3] = {1u, 2u, 0u};
#endif

/* The single-keyboard device, shared with the legacy build for the before/after diff. */
static void dev_keyboard(struct fake_dev *d, struct cfg_builder *b)
{
	cfg_begin(b, 1u);
	cfg_hid_iface(b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_end(b);
	fake_dev_init(d, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b->buf, b->len);
	fake_dev_iface_add(d, 0u, kb_desc, sizeof(kb_desc));
	fake_dev_ep_add(d, 0x81u);
}

/* The receiver of the brief: keyboard on interface 0 / endpoint 0x82, mouse on interface 1 /
 * endpoint 0x81 — the endpoint numbers need not grow with the interface numbers. */
#ifndef DTV_XHCI_HOST_LEGACY
static void dev_kbd_mouse(struct fake_dev *d, struct cfg_builder *b)
{
	cfg_begin(b, 1u);
	cfg_hid_iface(b, 0u, 0u, 1u, 1u, 8u, 0x82u, 8u, 10u); /* keyboard, dci 5 */
	cfg_hid_iface(b, 1u, 0u, 1u, 2u, 3u, 0x81u, 8u, 8u);  /* mouse, dci 3 */
	cfg_end(b);
	fake_dev_init(d, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b->buf, b->len);
	fake_dev_iface_add(d, 0u, kb_desc, sizeof(kb_desc));
	fake_dev_iface_add(d, 1u, mouse_desc, sizeof(mouse_desc));
	fake_dev_ep_add(d, 0x82u);
	fake_dev_ep_add(d, 0x81u);
}

#endif /* !DTV_XHCI_HOST_LEGACY */

static void scenario_keyboard(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;

	dev_keyboard(&dev, &b);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 1u);
	CHECK(dtv_xhci_hid_count(&h->x) == 1u);
	CHECK(h->x.hid[0].present);
	CHECK(h->x.hid[0].d.interface == 0u);
	CHECK(h->x.hid[0].dci == 3u);
	fake_feed(&h->f, &dev, 0x81u, kb_report, sizeof(kb_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(g_nreports == 1u);
	CHECK(g_reports[0].unit == 0u && g_reports[0].len == 8u &&
	      memcmp(g_reports[0].data, kb_report, 8u) == 0);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.allocs_total > 0u);
	CHECK(h->f.strict_count == 0u);
}

#ifndef DTV_XHCI_HOST_LEGACY
static void scenario_kbd_mouse(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;
	struct dtv_xhci_hid *kb;
	struct dtv_xhci_hid *mo;

	dev_kbd_mouse(&dev, &b);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 2u);
	CHECK(dtv_xhci_hid_count(&h->x) == 2u);
	kb = &h->x.hid[0];
	mo = &h->x.hid[1];
	CHECK(kb->present && mo->present);
	CHECK(kb->owner == 0u && mo->owner == 0u); /* the mouse shares the keyboard's slot */
	CHECK(kb->slot == mo->slot);
	CHECK(kb->dci == 5u && mo->dci == 3u);
	CHECK(kb->generation != mo->generation);
	/* one slot, one configuration, two endpoints */
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_ENABLE_SLOT) == 1u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_ADDRESS_DEVICE) == 1u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_CONFIGURE_EP) == 2u);
	CHECK(fake_count_req(&h->f, 0x00u, DTV_USB_REQ_SET_CONFIGURATION) == 1u);
	/* the second Configure Endpoint kept Context Entries at the highest DCI in use
	 * (the keyboard's dci 5), not at the new dci 3 */
	CHECK(fake_configure_entries(&h->f, 0u) == 5u);
	CHECK(fake_configure_entries(&h->f, 1u) == 5u);
	/* both report descriptors were fetched, each to its own interface number */
	CHECK(fake_count_report_req(&h->f, 0u) == 1u);
	CHECK(fake_count_report_req(&h->f, 1u) == 1u);
	/* the log line of today, for each unit */
	CHECK(fake_log_count(&h->f,
			     "dtv xhci: hid0: port 1 full-speed 045e:0745, slot 1, interface 0 "
			     "class 3/1/1, IN 0x82 8 B interval 10 (dci 5), report descriptor 8 "
			     "bytes") == 1u);
	CHECK(fake_log_count(&h->f,
			     "dtv xhci: hid1: port 1 full-speed 045e:0745, slot 1, interface 1 "
			     "class 3/1/2, IN 0x81 8 B interval 8 (dci 3), report descriptor 3 "
			     "bytes") == 1u);
	/* reports reach the unit of their own interface, not the owner's */
	fake_feed(&h->f, &dev, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 2);
	CHECK(g_nreports == 2u);
	CHECK(g_reports[0].unit == 0u && g_reports[0].len == 8u &&
	      memcmp(g_reports[0].data, kb_report, 8u) == 0);
	CHECK(g_reports[1].unit == 1u && g_reports[1].len == 3u &&
	      memcmp(g_reports[1].data, mouse_report, 3u) == 0);
	CHECK(kb->reports_seen == 1u && mo->reports_seen == 1u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_mouse_too_large(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;
	uint32_t ncmds;
	size_t nlog;

	/* the mouse's report descriptor is beyond this core's DTV_XHCI_HID_DESC_MAX */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x82u, 8u, 10u);
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 600u, 0x81u, 8u, 8u);
	cfg_end(&b);
	fake_dev_init(&dev, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b.buf, b.len);
	fake_dev_iface_add(&dev, 0u, kb_desc, sizeof(kb_desc));
	fake_dev_ep_add(&dev, 0x82u);
	fake_dev_ep_add(&dev, 0x81u);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 1u);
	CHECK(dtv_xhci_hid_count(&h->x) == 1u);
	CHECK(h->x.hid[0].present && !h->x.hid[1].present);
	CHECK(fake_log_count(&h->f, "beyond this core's") == 1u);
	/* the keyboard works */
	fake_feed(&h->f, &dev, 0x82u, kb_report, sizeof(kb_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(g_nreports == 1u && g_reports[0].unit == 0u);
	/* dropped once: another scan binds nothing, commands nothing, logs nothing */
	ncmds = h->f.ncmds;
	nlog = strlen(h->f.log_text);
	CHECK(host_attach_all(h) == 0u);
	CHECK(h->f.ncmds == ncmds);
	CHECK(strlen(h->f.log_text) == nlog);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

/* An interface dropped after its endpoint was configured leaves that endpoint on the slot, and
 * the next interface may not take Context Entries below it. */
static void scenario_dropped_then_next(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;

	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, sizeof(kb_desc), 0x81u, 8u, 10u);
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, sizeof(mouse_desc), 0x83u, 8u, 8u);
	cfg_hid_iface(&b, 2u, 0u, 0u, 0u, sizeof(mouse_desc), 0x82u, 8u, 8u);
	cfg_end(&b);
	fake_dev_init(&dev, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b.buf, b.len);
	fake_dev_iface_add(&dev, 0u, kb_desc, sizeof(kb_desc));
	fake_dev_iface_add(&dev, 1u, mouse_desc, sizeof(mouse_desc));
	fake_dev_iface_add(&dev, 2u, mouse_desc, sizeof(mouse_desc));
	dev.iface[1].stall_report = true;
	fake_dev_ep_add(&dev, 0x81u);
	fake_dev_ep_add(&dev, 0x83u);
	fake_dev_ep_add(&dev, 0x82u);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 2u);
	CHECK(h->x.hid[0].present && h->x.hid[0].d.interface == 0u);
	CHECK(h->x.hid[1].present && h->x.hid[1].d.interface == 2u);
	fake_feed(&h->f, &dev, 0x82u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(g_nreports == 1u && g_reports[0].unit == 1u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_mouse_stall(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;

	dev_kbd_mouse(&dev, &b);
	dev.iface[1].stall_report = true;
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 1u);
	CHECK(dtv_xhci_hid_count(&h->x) == 1u);
	CHECK(h->x.hid[0].present && !h->x.hid[1].present);
	/* one line for the dropped interface, and the first interface stays bound */
	CHECK(fake_log_count(&h->f, "interface 1 not bound, error -32: dropped") == 1u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_DISABLE_SLOT) == 0u);
	CHECK(fake_count_req(&h->f, 0x00u, DTV_USB_REQ_SET_CONFIGURATION) == 1u);
	/* the STALL on EP0 was recovered: Reset Endpoint and Set TR Dequeue on dci 1 */
	CHECK(fake_count_cmd_dci(&h->f, DTV_XHCI_TRB_RESET_EP, 1u) == 1u);
	CHECK(fake_count_cmd_dci(&h->f, DTV_XHCI_TRB_SET_TR_DEQ, 1u) == 1u);
	/* the keyboard still works */
	fake_feed(&h->f, &dev, 0x82u, kb_report, sizeof(kb_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(g_nreports == 1u && g_reports[0].unit == 0u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_duplicate_endpoint(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;

	/* two interfaces with the same interrupt IN endpoint: malformed, the second is
	 * dropped before it is configured, and the first keeps working */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x81u, 8u, 8u); /* same endpoint as interface 0 */
	cfg_end(&b);
	fake_dev_init(&dev, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b.buf, b.len);
	fake_dev_iface_add(&dev, 0u, kb_desc, sizeof(kb_desc));
	fake_dev_iface_add(&dev, 1u, mouse_desc, sizeof(mouse_desc));
	fake_dev_ep_add(&dev, 0x81u);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 1u);
	CHECK(dtv_xhci_hid_count(&h->x) == 1u);
	CHECK(h->x.hid[0].present && !h->x.hid[1].present);
	CHECK(fake_log_count(&h->f, "malformed: dropped") == 1u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_CONFIGURE_EP) == 1u);
	fake_feed(&h->f, &dev, 0x81u, kb_report, sizeof(kb_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(g_nreports == 1u && g_reports[0].unit == 0u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_leave_return(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;
	uint32_t gen0;
	uint32_t gen1;
	uint32_t ncmds;

	dev_kbd_mouse(&dev, &b);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 2u);
	gen0 = h->x.hid[0].generation;
	gen1 = h->x.hid[1].generation;
	/* the device leaves: both units absent, one Disable Slot, by the owner */
	fake_disconnect(&h->f, 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(dtv_xhci_hid_count(&h->x) == 0u);
	CHECK(!h->x.hid[0].present && !h->x.hid[1].present);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_DISABLE_SLOT) == 1u);
	CHECK(!h->f.slots[1].enabled);
	CHECK(fake_log_count(&h->f, "dtv xhci: hid0: port 1: device gone, slot 1 disabled") == 1u);
	CHECK(fake_log_count(&h->f,
			     "dtv xhci: hid1: port 1: device gone, slot 1 shared with hid0") == 1u);
	/* nothing may use the slot now */
	ncmds = h->f.ncmds;
	dtv_xhci_hid_recover(&h->x);
	CHECK(host_attach_all(h) == 0u);
	CHECK(h->f.ncmds == ncmds);
	/* it comes back: enumerated from the beginning, two units, new generations */
	fake_connect(&h->f, 1u, &dev);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(host_attach_all(h) == 2u);
	CHECK(dtv_xhci_hid_count(&h->x) == 2u);
	CHECK(h->x.hid[0].present && h->x.hid[1].present);
	CHECK(h->x.hid[0].generation != gen0 && h->x.hid[1].generation != gen1);
	CHECK(h->x.hid[0].owner == 0u && h->x.hid[1].owner == 0u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_ENABLE_SLOT) == 2u);
	CHECK(fake_count_req(&h->f, 0x00u, DTV_USB_REQ_SET_CONFIGURATION) == 2u);
	fake_feed(&h->f, &dev, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 2);
	CHECK(g_nreports == 2u);
	CHECK(g_reports[0].unit == 0u && g_reports[1].unit == 1u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_reorder(struct host *h)
{
	struct fake_dev dev_a;
	struct fake_dev dev_b;
	struct cfg_builder b;

	/* A unit that was an owner may come back as a shared one and the reverse: the
	 * owner is simply the free unit an attach call finds first. */
	dev_kbd_mouse(&dev_a, &b);
	dev_keyboard(&dev_b, &b);
	dev_b.vid = 0x046du;
	dev_b.pid = 0xc31cu;
	CHECK(host_start(h) == DTV_XHCI_OK);
	/* phase 1: B takes unit 0, A takes units 1 (owner) and 2 (shared) */
	fake_connect(&h->f, 2u, &dev_b);
	CHECK(host_attach_all(h) == 1u);
	fake_connect(&h->f, 1u, &dev_a);
	CHECK(host_attach_all(h) == 2u);
	CHECK(h->x.hid[0].present && h->x.hid[0].owner == 0u);
	CHECK(h->x.hid[1].present && h->x.hid[1].owner == 1u);
	CHECK(h->x.hid[2].present && h->x.hid[2].owner == 1u);
	CHECK(h->x.hid[1].slot == h->x.hid[2].slot);
	CHECK(h->x.hid[0].slot != h->x.hid[1].slot);
	/* phase 2: A leaves; B keeps unit 0 */
	fake_disconnect(&h->f, 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(dtv_xhci_hid_count(&h->x) == 1u);
	CHECK(h->x.hid[0].present && !h->x.hid[1].present && !h->x.hid[2].present);
	/* phase 3: A returns: unit 1, shared before, is the owner now */
	fake_connect(&h->f, 1u, &dev_a);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(host_attach_all(h) == 2u);
	CHECK(h->x.hid[1].present && h->x.hid[1].owner == 1u);
	CHECK(h->x.hid[2].present && h->x.hid[2].owner == 1u);
	CHECK(h->x.hid[1].d.interface == 0u && h->x.hid[2].d.interface == 1u);
	fake_feed(&h->f, &dev_a, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev_a, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 2);
	CHECK(g_nreports == 2u);
	CHECK(g_reports[0].unit == 1u && g_reports[1].unit == 2u);
	/* phase 4: both leave, A returns: unit 1, owner before, is shared now */
	fake_disconnect(&h->f, 2u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	fake_disconnect(&h->f, 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(dtv_xhci_hid_count(&h->x) == 0u);
	fake_connect(&h->f, 1u, &dev_a);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(host_attach_all(h) == 2u);
	CHECK(h->x.hid[0].present && h->x.hid[0].owner == 0u);
	CHECK(h->x.hid[1].present && h->x.hid[1].owner == 0u);
	CHECK(h->x.hid[0].d.interface == 0u && h->x.hid[1].d.interface == 1u);
	g_nreports = 0u;
	fake_feed(&h->f, &dev_a, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev_a, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 2);
	CHECK(g_nreports == 2u);
	CHECK(g_reports[0].unit == 0u && g_reports[1].unit == 1u);
	/* three leaves, three Disable Slot commands, one per device */
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_DISABLE_SLOT) == 3u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_two_receivers(struct host *h)
{
	struct fake_dev dev_a;
	struct fake_dev dev_b;
	struct cfg_builder b;

	dev_kbd_mouse(&dev_a, &b);
	dev_kbd_mouse(&dev_b, &b);
	dev_b.vid = 0x046du;
	dev_b.pid = 0xc52bu;
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev_a);
	fake_connect(&h->f, 2u, &dev_b);
	CHECK(host_attach_all(h) == 4u);
	CHECK(dtv_xhci_hid_count(&h->x) == 4u);
	CHECK(h->x.hid[0].owner == 0u && h->x.hid[1].owner == 0u);
	CHECK(h->x.hid[2].owner == 2u && h->x.hid[3].owner == 2u);
	CHECK(h->x.hid[0].slot != h->x.hid[2].slot);
	CHECK(h->x.hid[1].slot == h->x.hid[0].slot);
	CHECK(h->x.hid[3].slot == h->x.hid[2].slot);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_ENABLE_SLOT) == 2u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_CONFIGURE_EP) == 4u);
	CHECK(fake_count_req(&h->f, 0x00u, DTV_USB_REQ_SET_CONFIGURATION) == 2u);
	fake_feed(&h->f, &dev_a, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev_a, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	fake_feed(&h->f, &dev_b, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev_b, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 4);
	CHECK(g_nreports == 4u);
	CHECK(g_reports[0].unit == 0u && g_reports[1].unit == 1u);
	CHECK(g_reports[2].unit == 2u && g_reports[3].unit == 3u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_fifth_interface(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;
	uint32_t i;
	uint32_t ncmds;
	size_t nlog;

	/* five HID interfaces, one more than the core has units */
	cfg_begin(&b, 1u);
	for (i = 0u; i < 5u; i++) {
		cfg_hid_iface(&b, (uint8_t)i, 0u, 1u, (uint8_t)(i == 0u ? 1u : 2u), 8u,
			      (uint8_t)(0x81u + i), 8u, 10u);
	}
	cfg_end(&b);
	fake_dev_init(&dev, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b.buf, b.len);
	for (i = 0u; i < 5u; i++) {
		fake_dev_iface_add(&dev, (uint8_t)i, kb_desc, sizeof(kb_desc));
		fake_dev_ep_add(&dev, (uint8_t)(0x81u + i));
	}
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 4u);
	CHECK(dtv_xhci_hid_count(&h->x) == 4u);
	/* the fifth interface was left out with one line, and is never tried again */
	CHECK(fake_log_count(
		  &h->f, "stay unbound, this core binds at most 4 interfaces of one device") == 1u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_CONFIGURE_EP) == 4u);
	CHECK(fake_count_req(&h->f, 0x00u, DTV_USB_REQ_SET_CONFIGURATION) == 1u);
	ncmds = h->f.ncmds;
	nlog = strlen(h->f.log_text);
	CHECK(host_attach_all(h) == 0u);
	CHECK(h->f.ncmds == ncmds);
	CHECK(strlen(h->f.log_text) == nlog);
	/* the four bound interfaces deliver their reports */
	for (i = 0u; i < 4u; i++) {
		fake_feed(&h->f, &dev, (uint8_t)(0x81u + i), kb_report, sizeof(kb_report), 1u);
	}
	CHECK(dtv_xhci_poll(&h->x) >= 4);
	CHECK(g_nreports == 4u);
	for (i = 0u; i < 4u; i++) {
		CHECK(g_reports[i].unit == i);
	}
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_units_exhausted(struct host *h)
{
	struct fake_dev dev_a;
	struct fake_dev dev_b;
	struct cfg_builder b;
	uint32_t ncmds;
	size_t nlog;

	/* A holds three units, B's owner takes the fourth: B's second interface has no
	 * unit left. */
	cfg_begin(&b, 1u);
	cfg_hid_iface(&b, 0u, 0u, 1u, 1u, 8u, 0x81u, 8u, 10u);
	cfg_hid_iface(&b, 1u, 0u, 1u, 2u, 3u, 0x82u, 8u, 8u);
	cfg_hid_iface(&b, 2u, 0u, 1u, 2u, 3u, 0x83u, 8u, 8u);
	cfg_end(&b);
	fake_dev_init(&dev_a, DTV_XHCI_SPEED_FULL, 0x045eu, 0x0745u, b.buf, b.len);
	fake_dev_iface_add(&dev_a, 0u, kb_desc, sizeof(kb_desc));
	fake_dev_iface_add(&dev_a, 1u, mouse_desc, sizeof(mouse_desc));
	fake_dev_iface_add(&dev_a, 2u, mouse_desc, sizeof(mouse_desc));
	fake_dev_ep_add(&dev_a, 0x81u);
	fake_dev_ep_add(&dev_a, 0x82u);
	fake_dev_ep_add(&dev_a, 0x83u);
	dev_kbd_mouse(&dev_b, &b);
	dev_b.vid = 0x046du;
	dev_b.pid = 0xc52bu;
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev_a);
	fake_connect(&h->f, 2u, &dev_b);
	CHECK(host_attach_all(h) == 4u);
	CHECK(dtv_xhci_hid_count(&h->x) == 4u);
	/* one line for the interface left unbound when the last unit was taken, no error */
	CHECK(fake_log_count(&h->f, "left unbound, every one of the 4 units is bound") == 1u);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_CONFIGURE_EP) == 4u);
	/* and no retry at the next scan: no line, no command */
	ncmds = h->f.ncmds;
	nlog = strlen(h->f.log_text);
	CHECK(host_attach_all(h) == 0u);
	CHECK(h->f.ncmds == ncmds);
	CHECK(strlen(h->f.log_text) == nlog);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

static void scenario_vanish_mid_bind(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;

	/* the device dies when its second interface's report descriptor is requested */
	dev_kbd_mouse(&dev, &b);
	dev.iface[1].vanish_report = true;
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 1u);
	/* the gone device took every unit of its port with it, and the slot was disabled
	 * once; nothing used it after */
	CHECK(dtv_xhci_hid_count(&h->x) == 0u);
	CHECK(!h->x.hid[0].present);
	CHECK(fake_count_cmd(&h->f, DTV_XHCI_TRB_DISABLE_SLOT) == 1u);
	CHECK(!h->f.slots[1].enabled);
	CHECK(fake_log_count(&h->f, "not bound") == 0u); /* no drop line: the device left */
	CHECK(h->f.strict_count == 0u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
}

static void scenario_recover(struct host *h)
{
	struct fake_dev dev;
	struct cfg_builder b;

	dev_kbd_mouse(&dev, &b);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &dev);
	CHECK(host_attach_all(h) == 2u);
	/* halt the mouse's endpoint with an injected STALL completion */
	fake_inject_cc(&h->f, &dev, 0x81u, DTV_XHCI_CC_STALL);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(h->x.hid[1].halted);
	CHECK(!h->x.hid[0].halted);
	CHECK(h->x.hid[1].errors_seen == 1u);
	/* recover resets the shared unit on its own slot and DCI, not the owner's */
	dtv_xhci_hid_recover(&h->x);
	CHECK(!h->x.hid[1].halted);
	CHECK(fake_count_cmd_dci(&h->f, DTV_XHCI_TRB_RESET_EP, 3u) == 1u);
	CHECK(fake_count_cmd_dci(&h->f, DTV_XHCI_TRB_RESET_EP, 5u) == 0u);
	CHECK(fake_count_cmd_dci(&h->f, DTV_XHCI_TRB_SET_TR_DEQ, 3u) == 1u);
	/* both endpoints deliver again */
	fake_feed(&h->f, &dev, 0x82u, kb_report, sizeof(kb_report), 1u);
	fake_feed(&h->f, &dev, 0x81u, mouse_report, sizeof(mouse_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 2);
	CHECK(g_nreports == 2u);
	CHECK(g_reports[0].unit == 0u && g_reports[1].unit == 1u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

/* A SuperSpeed disk, as the adapter of the board shows itself: BOT, bulk IN and OUT. */
static void dev_disk(struct fake_dev *d, struct cfg_builder *b)
{
	static const uint8_t iface[] = {9u, DTV_USB_DT_INTERFACE, 0u, 0u, 2u, 0x08u, 0x06u, 0x50u, 0u,
					/* bulk IN, 1024 bytes, then its companion: a burst of 16 */
					7u, 0x05u, 0x81u, 0x02u, 0x00u, 0x04u, 0u, 6u, 0x30u, 15u, 0u,
					0u, 0u,
					/* bulk OUT */
					7u, 0x05u, 0x02u, 0x02u, 0x00u, 0x04u, 0u, 6u, 0x30u, 15u, 0u,
					0u, 0u};

	cfg_begin(b, 1u);
	cfg_put(b, iface, sizeof(iface));
	b->ifaces++;
	cfg_end(b);
	fake_dev_init(d, DTV_XHCI_SPEED_SUPER, 0x152du, 0x0562u, b->buf, b->len);
	d->ep0_mps = 9u; /* 2^9: a SuperSpeed device gives the exponent */
}

/*
 * The disk and a keyboard on one controller (board, 2026-12-27).  The keyboard makes the disk
 * scan last; the disk's link comes up after it, so the HID scan is the first to address the
 * disk, and lets it go.  The next disk scan must still reach it.
 */
static void scenario_disk_met_by_hid_scan(struct host *h)
{
	struct fake_dev kbd;
	struct fake_dev disk;
	struct cfg_builder kb;
	struct cfg_builder db;

	dev_keyboard(&kbd, &kb);
	dev_disk(&disk, &db);
	CHECK(host_start(h) == DTV_XHCI_OK);
	fake_connect(&h->f, 1u, &kbd);
	CHECK(dtv_xhci_attach_msd(&h->x) == DTV_XHCI_ENOTSUP);
	fake_connect(&h->f, 2u, &disk);
	CHECK(host_attach_all(h) == 1u);
	CHECK(h->f.ports[1].addressed); /* the HID scan has been there */
	CHECK(dtv_xhci_attach_msd(&h->x) == DTV_XHCI_OK);
	CHECK(h->x.msd_present && h->x.msd_port == 2u);
	CHECK(h->f.ports[1].resets == 1u);
	CHECK(h->x.hid[0].present); /* the keyboard keeps its slot */
	/* and it still types */
	fake_feed(&h->f, &kbd, 0x81u, kb_report, sizeof(kb_report), 1u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(g_nreports == 1u);
	/* a disk in use: no scan resets its port */
	CHECK(host_attach_all(h) == 0u);
	(void)dtv_xhci_attach_device(&h->x);
	CHECK(dtv_xhci_attach_msd(&h->x) == DTV_XHCI_OK);
	CHECK(h->f.ports[1].resets == 1u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}

/* The disk alone, met first by the enumeration probe; then a disk nothing has addressed. */
static void scenario_disk_met_by_probe(struct host *h)
{
	struct fake_dev disk;
	struct cfg_builder db;

	dev_disk(&disk, &db);
	CHECK(host_start(h) == DTV_XHCI_OK);
	CHECK(dtv_xhci_attach_msd(&h->x) == DTV_XHCI_ENODEVICE);
	fake_connect(&h->f, 2u, &disk);
	CHECK(dtv_xhci_attach_device(&h->x) == DTV_XHCI_OK);
	CHECK(dtv_xhci_attach_msd(&h->x) == DTV_XHCI_OK);
	CHECK(h->f.ports[1].resets == 1u);
	/* it leaves and comes back: a fresh device, which needs no reset */
	fake_disconnect(&h->f, 2u);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(!h->x.msd_present);
	fake_connect(&h->f, 2u, &disk);
	CHECK(dtv_xhci_poll(&h->x) >= 1);
	CHECK(dtv_xhci_attach_msd(&h->x) == DTV_XHCI_OK);
	CHECK(h->f.ports[1].resets == 1u);
	dtv_xhci_stop(&h->x);
	CHECK(h->f.allocs_outstanding == 0u);
	CHECK(h->f.strict_count == 0u);
}
#endif /* !DTV_XHCI_HOST_LEGACY */

int main(int argc, char **argv)
{
	static struct host h;
	const char *mode = argc > 1 ? argv[1] : "all";

	if (strcmp(mode, "trace-kbd") == 0) {
		host_init(&h);
		scenario_keyboard(&h);
		fputs(h.f.trace, stdout);
		return failures != 0u;
	}
	if (strcmp(mode, "all") != 0) {
		fprintf(stderr, "unknown mode %s\n", mode);
		return 2;
	}
	printf("== parser: one HID interface\n");
	test_parser_one();
#ifndef DTV_XHCI_HOST_LEGACY
	printf("== parser: the walk over two, three, vendor, alternate, incomplete interfaces\n");
	test_parser_walk();
	printf("== parser: a cut descriptor at every length\n");
	test_parser_cut();
	printf("== parser: a malformed descriptor stops the walk\n");
	test_parser_malformed();
#endif
	printf("== a keyboard alone\n");
	host_init(&h);
	scenario_keyboard(&h);
#ifndef DTV_XHCI_HOST_LEGACY
	printf("== keyboard and mouse of one receiver\n");
	host_init(&h);
	scenario_kbd_mouse(&h);
	printf("== the mouse's report descriptor too large\n");
	host_init(&h);
	scenario_mouse_too_large(&h);
	printf("== a STALL on the mouse's report descriptor\n");
	host_init(&h);
	scenario_mouse_stall(&h);
	printf("== an interface dropped once configured, then another\n");
	host_init(&h);
	scenario_dropped_then_next(&h);
	printf("== two interfaces with the same endpoint address\n");
	host_init(&h);
	scenario_duplicate_endpoint(&h);
	printf("== the device leaves, then comes back\n");
	host_init(&h);
	scenario_leave_return(&h);
	printf("== units come back in another order\n");
	host_init(&h);
	scenario_reorder(&h);
	printf("== two receivers: four units\n");
	host_init(&h);
	scenario_two_receivers(&h);
	printf("== a fifth interface: left out, no endless loop\n");
	host_init(&h);
	scenario_fifth_interface(&h);
	printf("== units run out with interfaces still to bind\n");
	host_init(&h);
	scenario_units_exhausted(&h);
	printf("== the device leaves while its second interface binds\n");
	host_init(&h);
	scenario_vanish_mid_bind(&h);
	printf("== recover: a halted shared unit is reset on its own slot and DCI\n");
	host_init(&h);
	scenario_recover(&h);
	printf("== a disk that the HID scan met first, beside a keyboard\n");
	host_init(&h);
	scenario_disk_met_by_hid_scan(&h);
	printf("== a disk that the enumeration probe met first\n");
	host_init(&h);
	scenario_disk_met_by_probe(&h);
#endif
	printf("\n%u checks, %u failed\n", checks, failures);
	return failures != 0u;
}
