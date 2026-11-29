/*
 * SAE J2534 driver for the DrewTech MongoosePro GM II, for Linux and Windows.
 *
 * Talks the device's serial wire protocol directly (USB CDC-ACM), as
 * reverse-engineered from the Windows driver monpa432.dll. re/0N-*.md in this
 * tree derive every byte below; "DLL:" comments name behaviour copied from it.
 *
 * Protocols: CAN, CAN_PS, SW_CAN_PS, ISO15765, ISO15765_PS, SW_ISO15765_PS,
 * ISO9141, ISO9141_PS, ISO14230, ISO14230_PS.
 *
 * Device selection: PassThruOpen(pName) with pName a /dev path (Windows: COMn),
 * else $MONGOOSE_PORT, else the first /dev/serial/by-id entry naming
 * Drew/Mongoose (Windows: the COM port of a present USB\VID_18E1&PID_0107).
 *
 * Frame:  [u16 len][u16 len^0x51E6] body[len]
 * Body:   [u16 dest][u16 src][u16 cmd][u16 seq][u16 min][u16 0][args...]
 *         dest/src = board | resource<<8 (host = 0, device = board 1);
 *         replies have cmd|0x8000, echo seq, status u32 at body[12].
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#include <setupapi.h>
#define PLATFORM "Windows"
#else
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#define PLATFORM "Linux"
#endif

#include "j2534.h"

#define DRIVER_VERSION "MongoosePro GM II " PLATFORM " 1.0.0"
#define DEVICE_ID 1
#define CHAN_BASE 0x10 /* ChannelIDs are CHAN_BASE + slot, never DEVICE_ID */
#define NCHAN 8
#define NFILT 80 /* 64 flow control (DLL limit) + pass/block */
#define NPER 10  /* periodic messages per channel (DLL limit) */
#define RXQ_MAX 16384
#define TXQ_MAX 4096
#define REPLY_MS 10000 /* DLL: 10 s for every reply (FUN_1006f930) */
#define DT_SNIFF_MODE 0x10000000

/* body[4:6] commands (monpa432 FUN_1003d880) */
enum {
	C_REPLY = 0x0001,
	C_OPEN_DEVICE = 0x0003,
	C_CLOSE_DEVICE = 0x0005,
	C_OPEN_CHAN = 0x0006,
	C_CLOSE_CHAN = 0x0007,
	C_TX = 0x0008,
	C_RX = 0x0009,
	C_IND = 0x000A,
	C_SET = 0x000B,
	C_GET = 0x000C,
	C_ADD = 0x000D,
	C_DEL = 0x000E,
	C_CLEAR = 0x0010,
	C_IOCTL = 0x0011,
	C_PIN = 0x0012,
	C_STRING = 0x0013,
	C_ECHO = 0x0100,
	C_JUMP_FW = 0x0103,
	C_BOARD_INFO = 0x0109,
	C_CHECK_CRN = 0x0111,
};

/* C_ADD / C_DEL / C_CLEAR object types, body[12:16] */
enum { OBJ_PASS, OBJ_BLOCK, OBJ_FLOW, OBJ_FUNCT, OBJ_PERIODIC };

/* C_IOCTL subtypes */
enum { IO_FIVE_BAUD, IO_FAST_INIT, IO_CLEAR_TX, IO_CLEAR_RX };

/* device status / indication codes */
#define ST_QUEUED 0x100
#define ST_QUEUE_FULL 0x101
#define ST_BUS_FAULT 0x105
#define IND_TX_DONE 0x106
#define IND_RX_START 0x107
#define IND_RX_BREAK 0x108
#define IND_TX_DONE_PERIODIC 0x10A
#define IND_RX_LOST 0x10B
#define IND_RX_CF_TIMEOUT 0x110
#define IND_RX_CF_INVALID 0x111
#define IND_RX_FC_TIMEOUT 0x115
#define IND_SWCAN_HS 0x116
#define IND_SWCAN_NS 0x117
#define IND_RX_OVERFLOW 0x119
#define ST_INIT_TIMEOUT 0x208
#define ST_FIVE_BAUD_FAILED 0x209
#define ST_VBATT_LOSS 0x20A

#define DEV_WORD 0x0001  /* board 1, resource 0: device-level commands */
#define GND_WORD 0x8101  /* resource 0x81: pin 15 short to ground */
#define DP_VBATT 3       /* device GetValue params */
#define DP_PROG_VOLTAGE 2
#define DP_P2_MAX 0x47   /* DLL sets 1 on every K-line connect */
#define DP_SWCAN_MODE 0x35

/* ---- helpers ---- */

static void put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }

static uint64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static struct timespec at_ms(uint64_t ms)
{
#ifdef _WIN32 /* winpthreads refuses CLOCK_MONOTONIC condvars: deadlines are wall clock */
	struct timespec t;
	uint64_t now = now_ms();
	ms = ms > now ? ms - now : 0;
	clock_gettime(CLOCK_REALTIME, &t);
	uint64_t ns = t.tv_nsec + ms % 1000 * 1000000;
	return (struct timespec){ .tv_sec = t.tv_sec + ms / 1000 + ns / 1000000000, .tv_nsec = ns % 1000000000 };
#else
	return (struct timespec){ .tv_sec = ms / 1000, .tv_nsec = ms % 1000 * 1000000 };
#endif
}

/* ---- state ---- */

enum kind { K_CAN, K_ISO15765, K_KLINE, K_J1850 };

struct rxmsg {
	struct rxmsg *next;
	uint32_t status, ts, txflags, size, edi;
	uint8_t data[];
};

struct txpend { /* sent, waiting for TxDone: loopback / ISO15765 TX_DONE source */
	struct txpend *next;
	uint16_t tid, min;
	uint32_t txflags, size;
	uint8_t data[];
};

struct filter {
	uint32_t id, handle, type, n, flags; /* flags: FC msg TxFlags (flow) or mask TxFlags */
	uint8_t mask[12], pat[12], fc[12];
	uint8_t *buf; /* ISO15765 reassembly in progress on this flow */
	uint32_t want, have, pad;
	uint8_t sn;
};

struct periodic {
	uint32_t id, handle, txflags, size;
	uint8_t data[12];
};

struct chan {
	int used;
	uint32_t proto, flags, baud, pins; /* pins = pinA<<8 | pinB, 0 = _PS not yet pinned */
	enum kind kind;
	int ps, sw, loopback, bits7;
	uint16_t word, word2; /* device resource(s); word2 = ISO15765 raw-CAN companion */
	int word2_open;
	int unit;
	struct rxmsg *head, *tail;
	unsigned n;
	int overflow;
	struct txpend *tx, *txtail;
	unsigned ntx;
	struct filter f[NFILT];
	struct periodic per[NPER];
};

/* A caller blocked on a reply (matched on seq). WriteMsgs also counts the
 * transaction's TxDone / failure indications. */
struct wait {
	struct wait *next;
	uint16_t seq;
	int done;
	uint8_t *buf;
	size_t cap, len;
	int tx;
	unsigned ndone;
	int alldone, failed;
	uint16_t fail_min;
	uint32_t fail_code;
};

static struct {
	int fd;
	pthread_t rx;
	volatile int running, dead;
	pthread_mutex_t mu;   /* everything below except wr/life/err */
	pthread_cond_t cv;    /* replies, rx messages, shutdown */
	pthread_mutex_t wr;   /* serial writes */
	pthread_mutex_t life; /* open/close/connect/disconnect/pinning */
	uint8_t seq;
	uint32_t next_id; /* FilterIDs and MsgIDs (DLL: one global counter) */
	struct wait *waits;
	struct chan ch[NCHAN];
	uint32_t fw, bl;
	char serial[40];
	int gnd; /* pin 15 shorted to ground */
	pthread_mutex_t errmu;
	char err[80];
	char why[80]; /* why the reader stopped; later calls report it */
} g = {
	.fd = -1,
	.mu = PTHREAD_MUTEX_INITIALIZER,
	.wr = PTHREAD_MUTEX_INITIALIZER,
	.life = PTHREAD_MUTEX_INITIALIZER,
	.errmu = PTHREAD_MUTEX_INITIALIZER,
};

__attribute__((constructor)) static void init_cv(void)
{
	pthread_condattr_t a;
	pthread_condattr_init(&a);
	pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
	pthread_cond_init(&g.cv, &a);
	pthread_condattr_destroy(&a);
}

static int32_t fail(int32_t code, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	pthread_mutex_lock(&g.errmu);
	vsnprintf(g.err, sizeof g.err, fmt, ap);
	pthread_mutex_unlock(&g.errmu);
	va_end(ap);
	return code;
}

/* ---- serial port ---- */

static _Thread_local char port_why[80]; /* why the last port_write/port_read failed */

#ifdef _WIN32
static const char *win_err(void)
{
	static _Thread_local char b[80];
	DWORD e = GetLastError();
	char m[128] = "";
	FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, m, sizeof m, NULL);
	m[strcspn(m, "\r\n")] = 0;
	snprintf(b, sizeof b, "%s (%lu)", m, e);
	return b;
}

/* Overlapped, or Windows would queue every write behind the reader's pending read. */
static int32_t port_open(const char *path, int *fd)
{
	char dev[64];
	snprintf(dev, sizeof dev, "%s%s", strncmp(path, "\\\\", 2) ? "\\\\.\\" : "", path);
	HANDLE h = CreateFileA(dev, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return GetLastError() == ERROR_ACCESS_DENIED ? fail(ERR_DEVICE_IN_USE, "%s is in use by another program", path)
							      : fail(ERR_DEVICE_NOT_CONNECTED, "open %s: %s", path, win_err());
	DCB d = { .DCBlength = sizeof d };
	/* ReadFile returns as soon as bytes arrive, or with none after 100 ms: poll() + read() */
	COMMTIMEOUTS to = { .ReadIntervalTimeout = MAXDWORD, .ReadTotalTimeoutMultiplier = MAXDWORD, .ReadTotalTimeoutConstant = 100 };
	BOOL ok = GetCommState(h, &d);
	if (ok) {
		d.BaudRate = CBR_115200;
		d.ByteSize = 8;
		d.Parity = NOPARITY;
		d.StopBits = ONESTOPBIT;
		d.fBinary = 1;
		d.fParity = d.fOutxCtsFlow = d.fOutxDsrFlow = d.fDsrSensitivity = d.fOutX = d.fInX = d.fNull = d.fAbortOnError = 0;
		d.fDtrControl = DTR_CONTROL_ENABLE;
		d.fRtsControl = RTS_CONTROL_ENABLE;
		ok = SetCommState(h, &d) && SetCommTimeouts(h, &to);
	}
	if (!ok || (*fd = _open_osfhandle((intptr_t)h, 0)) < 0) {
		int32_t rc = fail(ERR_FAILED, "configure %s: %s", path, win_err());
		CloseHandle(h);
		return rc;
	}
	PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR);
	return STATUS_NOERROR;
}

static int port_write(const uint8_t *p, size_t n) /* g.wr held */
{
	static HANDLE ev;
	HANDLE h = (HANDLE)_get_osfhandle(g.fd);
	OVERLAPPED o = { .hEvent = ev ? ev : (ev = CreateEventA(NULL, TRUE, FALSE, NULL)) };
	DWORD w = 0;
	BOOL ok = WriteFile(h, p, n, &w, &o) || (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(h, &o, &w, TRUE));
	if (ok && w == n)
		return 0;
	snprintf(port_why, sizeof port_why, "%s", ok ? "short write" : win_err());
	return -1;
}

/* >0 bytes read, 0 nothing within 100 ms, -1 device gone. Reader thread only. */
static ssize_t port_read(uint8_t *p, size_t n)
{
	static HANDLE ev;
	HANDLE h = (HANDLE)_get_osfhandle(g.fd);
	OVERLAPPED o = { .hEvent = ev ? ev : (ev = CreateEventA(NULL, TRUE, FALSE, NULL)) };
	DWORD k = 0;
	if (ReadFile(h, p, n, &k, &o) || (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(h, &o, &k, TRUE)))
		return k;
	snprintf(port_why, sizeof port_why, "read: %s", win_err());
	return -1;
}
#else
static int32_t port_open(const char *path, int *fd)
{
	*fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (*fd < 0)
		return fail(ERR_DEVICE_NOT_CONNECTED, "open %s: %s", path, strerror(errno));
	struct termios t;
	if (tcgetattr(*fd, &t) == 0) {
		cfmakeraw(&t);
		cfsetspeed(&t, B115200);
		t.c_cflag |= CLOCAL | CREAD;
		t.c_cc[VMIN] = 1;
		t.c_cc[VTIME] = 0;
		tcsetattr(*fd, TCSANOW, &t);
	}
	tcflush(*fd, TCIOFLUSH);
	return STATUS_NOERROR;
}

static int port_write(const uint8_t *p, size_t n) /* g.wr held */
{
	size_t off = 0;
	while (off < n) {
		ssize_t w = write(g.fd, p + off, n - off);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0) {
			snprintf(port_why, sizeof port_why, "%s", strerror(errno));
			return -1;
		}
		off += w;
	}
	return 0;
}

/* >0 bytes read, 0 nothing within 100 ms, -1 device gone. Reader thread only. */
static ssize_t port_read(uint8_t *p, size_t n)
{
	struct pollfd pf = { .fd = g.fd, .events = POLLIN };
	int r = poll(&pf, 1, 100);
	if (r < 0 && errno == EINTR)
		return 0;
	if (r < 0 || pf.revents & (POLLERR | POLLHUP | POLLNVAL)) {
		snprintf(port_why, sizeof port_why, "poll: %s", r < 0 ? strerror(errno)
			 : pf.revents & POLLHUP ? "hangup" : pf.revents & POLLNVAL ? "fd not open" : "error");
		return -1;
	}
	if (!r)
		return 0;
	ssize_t k = read(g.fd, p, n);
	if (k < 0 && (errno == EINTR || errno == EAGAIN))
		return 0;
	if (k <= 0) {
		snprintf(port_why, sizeof port_why, "read: %s", k ? strerror(errno) : "EOF");
		return -1;
	}
	return k;
}
#endif

/* ---- transport ---- */

static int send_frame(const uint8_t *body, size_t n)
{
	uint8_t stack[256], *buf = n + 4 <= sizeof stack ? stack : malloc(n + 4);
	if (!buf) {
		snprintf(port_why, sizeof port_why, "out of memory");
		return -1;
	}
	put16(buf, n);
	put16(buf + 2, n ^ 0x51E6);
	memcpy(buf + 4, body, n);
	pthread_mutex_lock(&g.wr);
	int rc = port_write(buf, n + 4);
	pthread_mutex_unlock(&g.wr);
	if (buf != stack)
		free(buf);
	return rc;
}

static void hdr(uint8_t *b, size_t n, uint16_t word, uint16_t cmd)
{
	memset(b, 0, n);
	put16(b, word);
	put16(b + 4, cmd);
}

static uint16_t next_seq(void) /* g.mu held; DLL: 1..255 byte counter */
{
	g.seq = g.seq == 255 ? 1 : g.seq + 1;
	return g.seq;
}

static void wait_add(struct wait *w) /* g.mu held */
{
	w->seq = next_seq();
	w->next = g.waits;
	g.waits = w;
}

static void wait_del(struct wait *w) /* g.mu held */
{
	for (struct wait **p = &g.waits; *p; p = &(*p)->next)
		if (*p == w) {
			*p = w->next;
			return;
		}
}

/* Wait for w->done (or tx completion via cond) until deadline; g.mu held. */
static int wait_until(int *cond, uint64_t deadline)
{
	struct timespec dl = at_ms(deadline);
	while (!*cond && !g.dead)
		if (pthread_cond_timedwait(&g.cv, &g.mu, &dl) == ETIMEDOUT)
			break;
	return *cond;
}

/* Send a request and wait for its reply (copied to r, *rn = length).
 * Only transport errors are reported; see xfer() for the status. */
static int32_t xfer_raw(uint8_t *b, size_t n, uint8_t *r, size_t *rn, int ms)
{
	struct wait w = { .buf = r, .cap = *rn };
	pthread_mutex_lock(&g.mu);
	if (g.dead || g.fd < 0) {
		int32_t rc = fail(ERR_DEVICE_NOT_CONNECTED, "device lost: %s", g.fd < 0 ? "not open" : g.why);
		pthread_mutex_unlock(&g.mu);
		return rc;
	}
	wait_add(&w);
	put16(b + 6, w.seq);
	pthread_mutex_unlock(&g.mu);

	int sent = send_frame(b, n) == 0;

	pthread_mutex_lock(&g.mu);
	int got = sent && wait_until(&w.done, now_ms() + ms);
	wait_del(&w);
	pthread_mutex_unlock(&g.mu);

	if (!sent)
		return fail(ERR_DEVICE_NOT_CONNECTED, "write: %s", port_why);
	if (!got)
		return fail(ERR_DEVICE_NOT_CONNECTED, "no reply to command 0x%04X", get16(b + 4));
	*rn = w.len;
	return STATUS_NOERROR;
}

/* Map a reply's status to a J2534 code. Codes 0..0x1A are J2534's own. */
static int32_t dev_err(const uint8_t *r, size_t n)
{
	uint32_t st = n >= 16 ? get32(r + 12) : 0;
	if (!st)
		return STATUS_NOERROR;
	const char *text = n > 20 ? (const char *)r + 20 : "";
	int32_t code = st <= ERR_INVALID_DEVICE_ID ? (int32_t)st
		     : st == 0x205 || st == 0x206 ? ERR_PIN_INVALID
						   : ERR_FAILED;
	return fail(code, "device: %.*s (0x%X)", (int)(n > 20 ? strnlen(text, n - 20) : 0), text, st);
}

static int32_t xfer(uint8_t *b, size_t n, uint8_t *r, size_t *rn, int ms)
{
	uint8_t tmp[256];
	size_t tn = sizeof tmp;
	if (!r) {
		r = tmp;
		rn = &tn;
	}
	int32_t rc = xfer_raw(b, n, r, rn, ms);
	return rc ? rc : dev_err(r, *rn);
}

/* Command whose arguments are u32s at body[12:]. r/rn optional. */
static int32_t cmd(uint16_t word, uint16_t c, uint8_t *r, size_t *rn, int nargs, ...)
{
	uint8_t b[12 + 4 * 6];
	hdr(b, sizeof b, word, c);
	va_list ap;
	va_start(ap, nargs);
	for (int i = 0; i < nargs; i++)
		put32(b + 12 + 4 * i, va_arg(ap, uint32_t));
	va_end(ap);
	return xfer(b, 12 + 4 * nargs, r, rn, REPLY_MS);
}

static int32_t get_value(uint16_t word, uint32_t param, uint32_t *v)
{
	uint8_t r[256];
	size_t rn = sizeof r;
	int32_t rc = cmd(word, C_GET, r, &rn, 1, param);
	if (!rc && rn < 28)
		rc = fail(ERR_FAILED, "short GetValue reply");
	if (!rc)
		*v = get32(r + 24);
	return rc;
}

static int32_t set_value(uint16_t word, uint32_t param, uint32_t v)
{
	return cmd(word, C_SET, NULL, NULL, 2, param, v);
}

/* ---- receive path (rx thread, g.mu held) ---- */

static int kwp_len_ok(const uint8_t *d, uint32_t n, uint32_t flags);

static struct chan *chan_by_word(uint16_t word)
{
	for (int i = 0; i < NCHAN; i++) {
		struct chan *c = &g.ch[i];
		if (c->used && c->word && (c->word == word || c->word2 == word))
			return c;
	}
	return NULL;
}

static void push(struct chan *c, uint32_t status, uint32_t ts, uint32_t txflags, const uint8_t *d, uint32_t size, uint32_t edi)
{
	if (c->n >= RXQ_MAX) {
		c->overflow = 1;
		return;
	}
	struct rxmsg *m = malloc(sizeof *m + size);
	if (!m) {
		c->overflow = 1;
		return;
	}
	*m = (struct rxmsg){ .status = status, .ts = ts, .txflags = txflags, .size = size, .edi = edi };
	if (size)
		memcpy(m->data, d, size);
	if (c->tail)
		c->tail->next = m;
	else
		c->head = m;
	c->tail = m;
	c->n++;
	pthread_cond_broadcast(&g.cv);
}

static void flow_abort(struct filter *f)
{
	free(f->buf);
	f->buf = NULL;
}

/* ISO15765: the device segments on Tx and sends flow control, but hands
 * received SF/FF/CF frames up raw; the host reassembles (DLL FUN_1001fc80). */
static void iso_rx(struct chan *c, uint32_t st, uint32_t ts, const uint8_t *d, uint32_t len)
{
	uint32_t b29 = st & CAN_29BIT_ID;
	struct filter *f = NULL;
	for (int i = 0; i < NFILT && !f; i++) {
		struct filter *x = &c->f[i];
		if (!x->id || x->type != OBJ_FLOW || len <= x->n || (x->flags & CAN_29BIT_ID) != b29)
			continue;
		uint32_t k = 0;
		while (k < x->n && !((d[k] ^ x->pat[k]) & x->mask[k]))
			k++;
		if (k == x->n)
			f = x;
	}
	if (!f)
		return; /* ponytail: CAN_MIXED_FORMAT (non-ISO frames on this channel) unsupported */
	uint32_t n = f->n, base = b29 | (n == 5 ? ISO15765_ADDR_TYPE : 0);
	uint8_t pci = d[n];
	const uint8_t *p = d + n + 1;
	uint32_t avail = len - n - 1, pad = len != 12; /* DLL: any DLC < 8 frame flags a padding error */

	switch (pci >> 4) {
	case 0: { /* single frame */
		uint32_t dl = pci & 0xF;
		if (!dl || dl > avail)
			return;
		flow_abort(f);
		uint8_t m[12];
		memcpy(m, d, n);
		memcpy(m + n, p, dl);
		push(c, base | (pad ? ISO15765_PADDING_ERROR : 0), ts, 0, m, n + dl, n + dl);
		return;
	}
	case 1: { /* first frame */
		if (avail < 1)
			return;
		uint32_t dl = (pci & 0xF) << 8 | p[0];
		if (dl <= (n == 5 ? 6u : 7u))
			return;
		flow_abort(f);
		if (!(f->buf = malloc(n + dl)))
			return;
		memcpy(f->buf, d, n);
		f->want = dl;
		f->have = avail - 1 < dl ? avail - 1 : dl;
		memcpy(f->buf + n, p + 1, f->have);
		f->sn = 1;
		f->pad = pad;
		push(c, base | ISO15765_FIRST_FRAME, ts, 0, d, n, 0);
		return;
	}
	case 2: { /* consecutive frame */
		if (!f->buf)
			return;
		if ((pci & 0xF) != f->sn) {
			flow_abort(f);
			return;
		}
		f->sn = (f->sn + 1) & 0xF;
		uint32_t k = f->want - f->have < avail ? f->want - f->have : avail;
		memcpy(f->buf + n + f->have, p, k);
		f->have += k;
		f->pad |= pad;
		if (f->have == f->want) {
			push(c, base | (f->pad ? ISO15765_PADDING_ERROR : 0), ts, 0, f->buf, n + f->want, n + f->want);
			flow_abort(f);
		}
		return;
	}
	}
}

static void inbound(struct chan *c, const uint8_t *b, size_t n)
{
	uint32_t st = get32(b + 12), ts = get32(b + 16), size = get16(b + 20), edi = get16(b + 22);
	if (24 + size > n || edi > size)
		return;
	const uint8_t *d = b + 24;
	switch (c->kind) {
	case K_CAN:
		push(c, st & (c->sw ? 0xC0010100 : 0xC0000100), ts, 0, d, edi, edi);
		break;
	case K_ISO15765:
		iso_rx(c, st, ts, d, edi);
		break;
	case K_KLINE: {
		/* Device sends header+data then the checksum; DLL verifies and strips it. */
		int sniff = c->flags & DT_SNIFF_MODE;
		st &= 0x40000000;
		if (!sniff && (size < 2 || ((c->proto == ISO14230 || c->proto == ISO14230_PS) && !kwp_len_ok(d, edi, c->flags))))
			return; /* DLL: "Short Rx" / "doesn't match header" */
		if (size > edi && !(c->flags & ISO9141_NO_CHECKSUM)) {
			uint8_t s = 0;
			for (uint32_t i = 0; i < edi; i++)
				s += d[i];
			if (c->bits7)
				s &= 0x7F;
			if (s != d[edi])
				st |= 0x40000000;
		}
		if (st && !sniff)
			return;
		push(c, st, ts, 0, d, edi, edi);
		break;
	}
	case K_J1850:
		/* DLL FUN_1002e190: queued as the device sent it, unless rx_status has a bit set and the
		 * channel is not in sniff mode (its mask is all ones with DT_SNIFF_MODE, else zero). */
		if (st && !(c->flags & DT_SNIFF_MODE))
			return;
		push(c, st, ts, 0, d, size, edi);
		break;
	}
}

/* A transmitted message is confirmed: ISO15765 TX_DONE and/or loopback copy. */
static void tx_echo(struct chan *c, uint32_t txflags, const uint8_t *d, uint32_t size, uint32_t ts)
{
	uint32_t st = txflags & (ISO15765_ADDR_TYPE | CAN_29BIT_ID);
	if (c->kind == K_ISO15765) {
		uint32_t n = txflags & ISO15765_ADDR_TYPE ? 5 : 4;
		push(c, TX_MSG_TYPE | TX_DONE | st, ts, txflags, d, n < size ? n : size, 0);
	}
	if (c->loopback)
		push(c, TX_MSG_TYPE | st, ts, txflags, d, size, size);
}

static void indication(struct chan *c, const uint8_t *b, size_t n)
{
	uint32_t code = get32(b + 12), ts = get32(b + 16);
	uint16_t tid = get16(b + 6), min = get16(b + 8);
	switch (code) {
	case IND_TX_DONE:
		/* DLL: pop the pending queue up to the (tid, min) that completed. */
		while (c->tx) {
			struct txpend *t = c->tx;
			int hit = t->tid == tid && t->min == min;
			if (hit)
				tx_echo(c, t->txflags, t->data, t->size, ts);
			if (!(c->tx = t->next))
				c->txtail = NULL;
			c->ntx--;
			free(t);
			if (hit)
				break;
		}
		break;
	case IND_TX_DONE_PERIODIC:
		for (int i = 0; i < NPER; i++)
			if (c->per[i].id && (c->per[i].handle & 0xFFFF) == min)
				tx_echo(c, c->per[i].txflags, c->per[i].data, c->per[i].size, ts);
		break;
	case IND_RX_START:
		if (c->kind == K_KLINE)
			push(c, START_OF_MESSAGE, ts, 0, NULL, 0, 0);
		break;
	case IND_RX_BREAK:
		if (c->kind == K_KLINE && c->flags & DT_SNIFF_MODE)
			push(c, RX_BREAK, ts, 0, NULL, 0, 0);
		break;
	case IND_SWCAN_HS:
	case IND_SWCAN_NS:
		if (c->sw)
			push(c, code == IND_SWCAN_HS ? SW_CAN_HS_RX : SW_CAN_NS_RX, ts, 0, NULL, 0, 0);
		break;
	case IND_RX_LOST:
	case IND_RX_OVERFLOW:
		c->overflow = 1;
		break;
	case IND_RX_CF_TIMEOUT:
	case IND_RX_CF_INVALID:
	case IND_RX_FC_TIMEOUT:
		if (n >= 24)
			for (int i = 0; i < NFILT; i++)
				if (c->f[i].id && c->f[i].type == OBJ_FLOW && c->f[i].handle == get32(b + 20))
					flow_abort(&c->f[i]);
		break;
	}
}

static int tx_failure(uint32_t code)
{
	switch (code) {
	case 0x102 ... 0x105:
	case 0x10D:
	case 0x112 ... 0x114:
	case 0x118:
	case 0x11E ... 0x121:
		return 1;
	}
	return 0;
}

static void dispatch(const uint8_t *b, size_t n)
{
	uint16_t c = get16(b + 4), seq = get16(b + 6);
	if (c & 0x8000 || c == C_REPLY) {
		if (get16(b)) /* not addressed to the host */
			return;
		for (struct wait *w = g.waits; w; w = w->next)
			if (w->seq == seq && !w->done) {
				w->len = n < w->cap ? n : w->cap;
				memcpy(w->buf, b, w->len);
				w->done = 1;
				pthread_cond_broadcast(&g.cv);
				break;
			}
		return;
	}
	struct chan *ch = chan_by_word(get16(b + 2));
	if (c == C_RX && ch && n >= 24) {
		inbound(ch, b, n);
	} else if (c == C_IND && n >= 20) {
		uint32_t code = get32(b + 12);
		if (seq)
			for (struct wait *w = g.waits; w; w = w->next)
				if (w->tx && w->seq == seq) {
					if (code == IND_TX_DONE) {
						w->ndone++;
						w->alldone |= get16(b + 8) == 1;
					} else if (tx_failure(code) && !w->failed) {
						w->failed = 1;
						w->fail_min = get16(b + 8);
						w->fail_code = code;
					}
					pthread_cond_broadcast(&g.cv);
				}
		if (ch)
			indication(ch, b, n);
	}
}

static void *rx_loop(void *arg)
{
	(void)arg;
	static uint8_t buf[65536 + 8];
	size_t have = 0;
	char why[80] = "";
	while (g.running) {
		ssize_t k = port_read(buf + have, sizeof buf - have);
		if (k < 0) {
			snprintf(why, sizeof why, "%s", port_why);
			break;
		}
		if (!k)
			continue;
		have += k;
		size_t off = 0;
		pthread_mutex_lock(&g.mu);
		while (have - off >= 4) {
			const uint8_t *f = buf + off;
			uint16_t len = get16(f);
			if (get16(f + 2) != (len ^ 0x51E6) || len < 12) {
				off++; /* resync */
				continue;
			}
			if (have - off < (size_t)len + 4)
				break;
			dispatch(f + 4, len);
			off += len + 4;
		}
		pthread_mutex_unlock(&g.mu);
		memmove(buf, buf + off, have - off);
		have -= off;
	}
	pthread_mutex_lock(&g.mu);
	g.dead = 1;
	snprintf(g.why, sizeof g.why, "%s", why[0] ? why : "closed");
	pthread_cond_broadcast(&g.cv);
	pthread_mutex_unlock(&g.mu);
	if (why[0]) { /* not a PassThruClose: the one moment the cause is known */
		fail(ERR_DEVICE_NOT_CONNECTED, "device lost: %s", why);
		fprintf(stderr, "mongoose: device lost: %s\n", why);
	}
	return NULL;
}

/* ---- channels & resources ---- */

/* Device resources by protocol and J1962 pins (re/01-connect.md §2.2).
 * unit = hardware block; only one resource per unit may be open. */
static const struct res {
	uint32_t proto, pins;
	uint16_t word, word2;
	int unit;
} restab[] = {
	{ CAN, 0x060E, 0x0501, 0, 1 },
	{ CAN_PS, 0x060E, 0x0501, 0, 1 },
	{ CAN_PS, 0x030B, 0x1501, 0, 3 },
	{ CAN_PS, 0x0C0D, 0x1501, 0, 3 },
	{ ISO15765, 0x060E, 0x0601, 0x0501, 1 },
	{ ISO15765_PS, 0x060E, 0x0601, 0x0501, 1 },
	{ ISO15765_PS, 0x030B, 0x1601, 0x1501, 3 },
	{ ISO15765_PS, 0x0C0D, 0x1601, 0x1501, 3 },
	{ SW_CAN_PS, 0x0100, 0x1701, 0, 3 },
	{ SW_ISO15765_PS, 0x0100, 0x1801, 0x1701, 3 },
	{ ISO9141, 0x070F, 0x0301, 0, 4 },
	{ ISO14230, 0x070F, 0x0401, 0, 4 },
	{ J1850VPW, 0x0200, 0x0101, 0, 2 },
	{ J1850VPW_PS, 0x0200, 0x0101, 0, 2 },
};

static const struct res *res_find(uint32_t proto, uint32_t pins)
{
	static struct res kps;
	if (proto == ISO9141_PS || proto == ISO14230_PS) {
		static const uint16_t ok[] = { 0x0300, 0x0600, 0x0700, 0x070F, 0x0800, 0x0900, 0x0C00, 0x0D00 };
		for (size_t i = 0; i < sizeof ok / sizeof *ok; i++)
			if (pins == ok[i]) {
				kps = (struct res){ proto, pins, proto == ISO9141_PS ? 0x0301 : 0x0401, 0, 4 };
				return &kps;
			}
		return NULL;
	}
	for (size_t i = 0; i < sizeof restab / sizeof *restab; i++)
		if (restab[i].proto == proto && (!pins || restab[i].pins == pins))
			return &restab[i];
	return NULL;
}

static struct chan *chan_get(uint32_t id, int32_t *rc) /* g.mu held */
{
	*rc = STATUS_NOERROR;
	if (g.fd < 0)
		*rc = fail(ERR_DEVICE_NOT_CONNECTED, "device not open");
	else if (id < CHAN_BASE || id >= CHAN_BASE + NCHAN || !g.ch[id - CHAN_BASE].used)
		*rc = fail(ERR_INVALID_CHANNEL_ID, "invalid ChannelID %u", id);
	else if (!g.ch[id - CHAN_BASE].pins)
		*rc = fail(ERR_PIN_INVALID, "set J1962_PINS first");
	return *rc ? NULL : &g.ch[id - CHAN_BASE];
}

static int pin_used(uint32_t pins, const struct chan *self)
{
	for (int i = 0; i < NCHAN; i++) {
		const struct chan *c = &g.ch[i];
		if (!c->used || c == self || !c->pins)
			continue;
		uint8_t a[2] = { pins >> 8, pins & 0xFF }, b[2] = { c->pins >> 8, c->pins & 0xFF };
		for (int x = 0; x < 2; x++)
			for (int y = 0; y < 2; y++)
				if (a[x] && a[x] == b[y])
					return 1;
	}
	return g.gnd && ((pins >> 8) == 15 || (pins & 0xFF) == 15);
}

/* Open the channel's device resource on the given J1962 pins (g.life held). */
static int32_t chan_open(struct chan *c, uint32_t pins)
{
	const struct res *r = res_find(c->proto, c->ps ? pins : 0);
	if (!r)
		return fail(c->ps ? ERR_NOT_SUPPORTED : ERR_INVALID_PROTOCOL_ID, "no resource for protocol 0x%X pins 0x%04X", c->proto, pins);
	if (!c->ps)
		pins = r->pins;
	if (c->kind == K_KLINE && c->flags & ISO9141_K_LINE_ONLY)
		pins &= 0xFF00; /* no L line */

	pthread_mutex_lock(&g.mu);
	int busy = 0;
	for (int i = 0; i < NCHAN; i++)
		busy |= g.ch[i].used && &g.ch[i] != c && g.ch[i].pins && g.ch[i].unit == r->unit;
	int used = pin_used(pins, c);
	pthread_mutex_unlock(&g.mu);
	if (busy)
		return fail(ERR_CHANNEL_IN_USE, "hardware for protocol 0x%X is busy (MS-CAN and SW-CAN share one controller)", c->proto);
	if (used)
		return fail(ERR_PIN_INVALID, "pins 0x%04X already in use", pins);

	int32_t rc = cmd(r->word, C_OPEN_CHAN, NULL, NULL, 2, c->flags, c->baud);
	if (rc)
		return rc;
	int w2 = 0;
	if (c->ps && r->word2) { /* DLL: ISO15765_PS opens its raw-CAN companion too */
		if ((rc = cmd(r->word2, C_OPEN_CHAN, NULL, NULL, 2, c->flags, c->baud)))
			goto close;
		w2 = 1;
	}
	if ((rc = cmd(r->word, C_PIN, NULL, NULL, 3, 1, pins >> 8, pins & 0xFF)))
		goto close;
	if (c->kind == K_KLINE && (rc = set_value(r->word, DP_P2_MAX, 1)))
		goto close;

	pthread_mutex_lock(&g.mu);
	c->word = r->word;
	c->word2 = r->word2;
	c->word2_open = w2;
	c->unit = r->unit;
	c->pins = pins ? pins : 0xFFFF;
	pthread_mutex_unlock(&g.mu);
	return STATUS_NOERROR;
close:
	cmd(r->word, C_CLOSE_CHAN, NULL, NULL, 0);
	if (w2)
		cmd(r->word2, C_CLOSE_CHAN, NULL, NULL, 0);
	return rc;
}

static void chan_free(struct chan *c) /* g.mu held */
{
	while (c->head) {
		struct rxmsg *m = c->head;
		c->head = m->next;
		free(m);
	}
	while (c->tx) {
		struct txpend *t = c->tx;
		c->tx = t->next;
		free(t);
	}
	for (int i = 0; i < NFILT; i++)
		flow_abort(&c->f[i]);
	memset(c, 0, sizeof *c);
	pthread_cond_broadcast(&g.cv);
}

/* ---- message validation ---- */

/* ISO14230: DataSize must match the length the format byte implies. */
static int kwp_len_ok(const uint8_t *d, uint32_t n, uint32_t flags)
{
	if (n < 1)
		return 0;
	if (d[0] >> 6 == 1) /* CARB mode */
		return 1;
	uint32_t hl = d[0] >> 6 ? 3 : 1, len = d[0] & 0x3F;
	if (!len) {
		if (n < hl + 1)
			return 0;
		len = d[hl++];
	}
	return n == hl + len + (flags & ISO9141_NO_CHECKSUM ? 1 : 0);
}

static int kwp_ok(const PASSTHRU_MSG *m, uint32_t flags)
{
	return kwp_len_ok(m->Data, m->DataSize, flags);
}

static int32_t msg_check(const struct chan *c, const PASSTHRU_MSG *m, int periodic)
{
	if (m->ProtocolID != c->proto)
		return fail(ERR_MSG_PROTOCOL_ID, "message ProtocolID 0x%X on a 0x%X channel", m->ProtocolID, c->proto);
	uint32_t n = m->DataSize, ext = m->TxFlags & ISO15765_ADDR_TYPE ? 1 : 0;
	switch (c->kind) {
	case K_CAN:
		if (n < 4 || n > 12)
			return fail(ERR_INVALID_MSG, "CAN DataSize %u not 4..12", n);
		break;
	case K_ISO15765:
		if (n < 4 + ext || n > (periodic ? 11 : 4099 + ext))
			return fail(ERR_INVALID_MSG, "ISO15765 DataSize %u out of range", n);
		break;
	case K_KLINE:
		if (n < 1 || n > (periodic ? 12 : PASSTHRU_MSG_DATA_SIZE))
			return fail(ERR_INVALID_MSG, "K-line DataSize %u out of range", n);
		if ((c->proto == ISO14230 || c->proto == ISO14230_PS) && !kwp_ok(m, c->flags))
			return fail(ERR_INVALID_MSG, "ISO14230 header length does not match DataSize %u", n);
		return STATUS_NOERROR;
	case K_J1850:
		if (n < 1 || n > (periodic ? 12 : PASSTHRU_MSG_DATA_SIZE))
			return fail(ERR_INVALID_MSG, "J1850VPW DataSize %u out of range", n);
		return STATUS_NOERROR;
	}
	uint32_t id = (uint32_t)m->Data[0] << 24 | m->Data[1] << 16 | m->Data[2] << 8 | m->Data[3];
	int b29 = m->TxFlags & CAN_29BIT_ID;
	if (!(c->flags & CAN_ID_BOTH) && !b29 != !(c->flags & CAN_29BIT_ID))
		return fail(ERR_INVALID_MSG, "%s message on a %s channel", b29 ? "29-bit" : "11-bit", b29 ? "11-bit" : "29-bit");
	if (id > (b29 ? 0x1FFFFFFFu : 0x7FFu))
		return fail(ERR_INVALID_MSG, "CAN id 0x%X out of range", id);
	return STATUS_NOERROR;
}

/* ISO15765 multi-frame Tx needs a flow-control filter whose FC id matches (DLL FUN_1001e220). */
static int has_flow(const struct chan *c, const PASSTHRU_MSG *m)
{
	uint32_t n = m->TxFlags & ISO15765_ADDR_TYPE ? 5 : 4;
	if (m->DataSize <= n + (n == 5 ? 6 : 7))
		return 1;
	for (int i = 0; i < NFILT; i++) {
		const struct filter *f = &c->f[i];
		if (!f->id || f->type != OBJ_FLOW || f->n != n || (f->flags & CAN_29BIT_ID) != (m->TxFlags & CAN_29BIT_ID))
			continue;
		uint32_t k = 0;
		while (k < n && !((f->fc[k] ^ m->Data[k]) & f->mask[k]))
			k++;
		if (k == n)
			return 1;
	}
	return 0;
}

/* ---- API ---- */

#ifdef _WIN32
#define NO_PORT "no Mongoose COM port; install the USB Serial (CDC) driver or set MONGOOSE_PORT"

static const char *find_port(const char *name)
{
	static char port[32];
	if (name && (!strncasecmp(name, "COM", 3) || !strncmp(name, "\\\\", 2)))
		return name;
	const char *env = getenv("MONGOOSE_PORT");
	if (env && *env)
		return env;
	HDEVINFO set = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
	if (set == INVALID_HANDLE_VALUE)
		return NULL;
	const char *found = NULL;
	SP_DEVINFO_DATA d = { .cbSize = sizeof d };
	char id[200];
	for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(set, i, &d); i++) {
		if (!SetupDiGetDeviceInstanceIdA(set, &d, id, sizeof id, NULL) || strncasecmp(id, "USB\\VID_18E1&PID_0107", 21))
			continue;
		HKEY k = SetupDiOpenDevRegKey(set, &d, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
		if (k == INVALID_HANDLE_VALUE)
			continue;
		DWORD n = sizeof port - 1, type;
		if (!RegQueryValueExA(k, "PortName", NULL, &type, (BYTE *)port, &n) && type == REG_SZ) {
			port[n] = 0;
			found = port;
		}
		RegCloseKey(k);
	}
	SetupDiDestroyDeviceInfoList(set);
	return found;
}
#else
#define NO_PORT "no Mongoose found; set MONGOOSE_PORT"

static const char *find_port(const char *name)
{
	static char path[300];
	if (name && name[0] == '/')
		return name;
	const char *env = getenv("MONGOOSE_PORT");
	if (env && *env)
		return env;
	DIR *d = opendir("/dev/serial/by-id");
	if (!d)
		return NULL;
	const char *found = NULL;
	for (struct dirent *e; !found && (e = readdir(d));)
		if (strcasestr(e->d_name, "mongoose") || strcasestr(e->d_name, "drew")) {
			snprintf(path, sizeof path, "/dev/serial/by-id/%s", e->d_name);
			found = path;
		}
	closedir(d);
	return found;
}
#endif

static void dev_shutdown(void) /* g.life held */
{
	if (g.fd < 0)
		return;
	pthread_mutex_lock(&g.mu);
	g.running = 0;
	pthread_mutex_unlock(&g.mu);
	pthread_join(g.rx, NULL);
	close(g.fd);
	pthread_mutex_lock(&g.mu);
	g.fd = -1;
	for (int i = 0; i < NCHAN; i++)
		chan_free(&g.ch[i]);
	g.gnd = 0;
	pthread_mutex_unlock(&g.mu);
}

/* PassThruOpen handshake (DLL order, re/01-connect.md §5). */
static int32_t dev_handshake(void)
{
	uint8_t r[256], b[16];
	size_t rn = sizeof r;
	hdr(b, 12, DEV_WORD, C_ECHO);
	xfer_raw(b, 12, r, &rn, 250); /* DLL: 250 ms, result ignored */
	rn = sizeof r;
	hdr(b, 12, DEV_WORD, C_BOARD_INFO);
	int32_t rc = xfer_raw(b, 12, r, &rn, REPLY_MS);
	if (rc)
		return rc;
	if (rn >= 40) { /* 8 board records of 20 bytes at body[20]; record 0 = this board */
		g.fw = get32(r + 32);
		g.bl = get32(r + 36);
	}
	uint32_t v;
	get_value(DEV_WORD, 0x2F, &v);
	if (g.fw >= 0x01010400) {
		rn = sizeof r;
		hdr(b, 12, DEV_WORD, C_CHECK_CRN);
		xfer_raw(b, 12, r, &rn, REPLY_MS);
	}
	rn = sizeof r;
	hdr(b, 12, DEV_WORD, C_JUMP_FW); /* status 7 = "Board already in firmware" */
	if ((rc = xfer_raw(b, 12, r, &rn, REPLY_MS)))
		return rc;
	rn = sizeof r;
	hdr(b, 12, DEV_WORD, C_OPEN_DEVICE);
	if ((rc = xfer_raw(b, 12, r, &rn, REPLY_MS)))
		return rc;
	if (rn >= 16 && get32(r + 12) == ST_VBATT_LOSS)
		return fail(ERR_FAILED, "no voltage on the vehicle connector");
	if ((rc = dev_err(r, rn)))
		return rc;
	rn = sizeof r;
	hdr(b, 12, DEV_WORD, C_BOARD_INFO);
	xfer_raw(b, 12, r, &rn, REPLY_MS);
	rn = sizeof r;
	if (!cmd(DEV_WORD, C_STRING, r, &rn, 1, 0) && rn > 24)
		snprintf(g.serial, sizeof g.serial, "%.*s", (int)strnlen((char *)r + 24, rn - 24), (char *)r + 24);
	return STATUS_NOERROR;
}

J2534_API int32_t PassThruOpen(void *pName, uint32_t *pDeviceID)
{
	if (!pDeviceID)
		return fail(ERR_NULL_PARAMETER, "pDeviceID is NULL");
	pthread_mutex_lock(&g.life);
	int32_t rc = STATUS_NOERROR;
	const char *port = find_port(pName);
	if (g.fd >= 0) {
		rc = fail(ERR_DEVICE_IN_USE, "device already open");
		goto out;
	}
	if (!port) {
		rc = fail(ERR_DEVICE_NOT_CONNECTED, NO_PORT);
		goto out;
	}
	int fd;
	if ((rc = port_open(port, &fd)))
		goto out;
	pthread_mutex_lock(&g.mu);
	g.fd = fd;
	g.running = 1;
	g.dead = 0;
	pthread_mutex_unlock(&g.mu);
	if (pthread_create(&g.rx, NULL, rx_loop, NULL)) {
		close(fd);
		g.fd = -1;
		rc = fail(ERR_FAILED, "pthread_create failed");
		goto out;
	}
	if ((rc = dev_handshake())) {
		dev_shutdown();
		goto out;
	}
	*pDeviceID = DEVICE_ID;
out:
	pthread_mutex_unlock(&g.life);
	return rc;
}

J2534_API int32_t PassThruClose(uint32_t DeviceID)
{
	pthread_mutex_lock(&g.life);
	int32_t rc = STATUS_NOERROR;
	if (DeviceID != DEVICE_ID || g.fd < 0)
		rc = fail(ERR_INVALID_DEVICE_ID, "invalid DeviceID %u", DeviceID);
	else {
		cmd(DEV_WORD, C_CLOSE_DEVICE, NULL, NULL, 0); /* DLL: no per-channel close */
		dev_shutdown();
	}
	pthread_mutex_unlock(&g.life);
	return rc;
}

J2534_API int32_t PassThruConnect(uint32_t DeviceID, uint32_t ProtocolID, uint32_t Flags, uint32_t BaudRate, uint32_t *pChannelID)
{
	if (!pChannelID)
		return fail(ERR_NULL_PARAMETER, "pChannelID is NULL");
	if (DeviceID != DEVICE_ID || g.fd < 0)
		return fail(ERR_INVALID_DEVICE_ID, "invalid DeviceID %u", DeviceID);

	struct chan tmpl = { .used = 1, .proto = ProtocolID, .flags = Flags, .baud = BaudRate, .loopback = 0 };
	uint32_t okflags;
	switch (ProtocolID) {
	case SW_CAN_PS:
		tmpl.sw = 1; /* fallthrough */
	case CAN:
	case CAN_PS:
		tmpl.kind = K_CAN;
		okflags = CAN_29BIT_ID | CAN_ID_BOTH | DT_SNIFF_MODE;
		break;
	case SW_ISO15765_PS:
		tmpl.sw = 1; /* fallthrough */
	case ISO15765:
	case ISO15765_PS:
		tmpl.kind = K_ISO15765;
		okflags = CAN_29BIT_ID | CAN_ID_BOTH | DT_SNIFF_MODE;
		break;
	case J1850VPW:
	case J1850VPW_PS:
		/* DLL FUN_1002d520 (strict mode): 10400 or 41600 (4x) only */
		tmpl.kind = K_J1850;
		okflags = DT_SNIFF_MODE;
		if (BaudRate != 10400 && BaudRate != 41600)
			return fail(ERR_INVALID_BAUDRATE, "J1850VPW baud %u, 10400 or 41600 (4x)", BaudRate);
		break;
	case ISO9141:
	case ISO14230:
	case ISO9141_PS:
	case ISO14230_PS:
		tmpl.kind = K_KLINE;
		okflags = ISO9141_NO_CHECKSUM | ISO9141_K_LINE_ONLY | DT_SNIFF_MODE;
		if (BaudRate < 5 || BaudRate > 500000)
			return fail(ERR_INVALID_BAUDRATE, "K-line baud %u not 5..500000", BaudRate);
		break;
	default:
		return fail(ERR_INVALID_PROTOCOL_ID, "ProtocolID 0x%X not supported", ProtocolID);
	}
	if (Flags & ~okflags)
		return fail(ERR_INVALID_FLAGS, "ConnectFlags 0x%X not valid for protocol 0x%X", Flags, ProtocolID);
	if (!BaudRate)
		return fail(ERR_INVALID_BAUDRATE, "baud rate 0");
	tmpl.ps = ProtocolID & 0x8000 ? 1 : 0;

	pthread_mutex_lock(&g.life);
	pthread_mutex_lock(&g.mu);
	int slot = -1;
	int32_t rc = STATUS_NOERROR;
	for (int i = 0; i < NCHAN; i++) {
		if (g.ch[i].used && g.ch[i].proto == ProtocolID && !tmpl.ps)
			rc = fail(ERR_CHANNEL_IN_USE, "a 0x%X channel is already open", ProtocolID);
		if (!g.ch[i].used && slot < 0)
			slot = i;
	}
	if (!rc && slot < 0)
		rc = fail(ERR_EXCEEDED_LIMIT, "too many channels");
	if (!rc)
		g.ch[slot] = tmpl;
	pthread_mutex_unlock(&g.mu);

	if (!rc && !tmpl.ps && (rc = chan_open(&g.ch[slot], 0))) {
		pthread_mutex_lock(&g.mu);
		chan_free(&g.ch[slot]);
		pthread_mutex_unlock(&g.mu);
	}
	if (!rc)
		*pChannelID = CHAN_BASE + slot;
	pthread_mutex_unlock(&g.life);
	return rc;
}

J2534_API int32_t PassThruDisconnect(uint32_t ChannelID)
{
	pthread_mutex_lock(&g.life);
	pthread_mutex_lock(&g.mu);
	int32_t rc = STATUS_NOERROR;
	struct chan *c = NULL;
	if (g.fd < 0)
		rc = fail(ERR_DEVICE_NOT_CONNECTED, "device not open");
	else if (ChannelID < CHAN_BASE || ChannelID >= CHAN_BASE + NCHAN || !g.ch[ChannelID - CHAN_BASE].used)
		rc = fail(ERR_INVALID_CHANNEL_ID, "invalid ChannelID %u", ChannelID);
	else
		c = &g.ch[ChannelID - CHAN_BASE];
	uint16_t w = c ? c->word : 0, w2 = c && c->word2_open ? c->word2 : 0;
	pthread_mutex_unlock(&g.mu);
	if (w) /* the firmware drops the channel's pins, filters and periodics with it */
		rc = cmd(w, C_CLOSE_CHAN, NULL, NULL, 0);
	if (w2)
		cmd(w2, C_CLOSE_CHAN, NULL, NULL, 0);
	if (c) {
		pthread_mutex_lock(&g.mu);
		chan_free(c);
		pthread_mutex_unlock(&g.mu);
	}
	pthread_mutex_unlock(&g.life);
	return rc;
}

J2534_API int32_t PassThruReadMsgs(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pNumMsgs, uint32_t Timeout)
{
	if (!pMsg || !pNumMsgs)
		return fail(ERR_NULL_PARAMETER, "pMsg or pNumMsgs is NULL");
	uint32_t want = *pNumMsgs, got = 0;
	*pNumMsgs = 0;
	pthread_mutex_lock(&g.mu);
	int32_t rc;
	struct chan *c = chan_get(ChannelID, &rc);
	if (!c)
		goto out;
	/* DLL: with a timeout, wait for all NumMsgs or the deadline. */
	struct timespec dl = at_ms(now_ms() + Timeout);
	while (Timeout && c->used && c->n < want && !g.dead)
		if (pthread_cond_timedwait(&g.cv, &g.mu, &dl) == ETIMEDOUT)
			break;
	if (!c->used) {
		rc = fail(ERR_INVALID_CHANNEL_ID, "channel disconnected");
		goto out;
	}
	for (; got < want && c->head; got++) {
		struct rxmsg *m = c->head;
		if (!(c->head = m->next))
			c->tail = NULL;
		c->n--;
		PASSTHRU_MSG *o = &pMsg[got];
		o->ProtocolID = c->proto;
		o->RxStatus = m->status;
		o->TxFlags = m->txflags;
		o->Timestamp = m->ts;
		o->DataSize = m->size;
		o->ExtraDataIndex = m->edi;
		memcpy(o->Data, m->data, m->size);
		free(m);
	}
	*pNumMsgs = got;
	if (c->overflow) {
		c->overflow = 0;
		rc = fail(ERR_BUFFER_OVERFLOW, "receive buffer overflowed, messages were lost");
	} else if (!got)
		rc = g.dead ? fail(ERR_DEVICE_NOT_CONNECTED, "device lost: %s", g.why) : ERR_BUFFER_EMPTY;
	else if (Timeout && got < want)
		rc = ERR_TIMEOUT;
out:
	pthread_mutex_unlock(&g.mu);
	return rc;
}

J2534_API int32_t PassThruWriteMsgs(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pNumMsgs, uint32_t Timeout)
{
	if (!pMsg || !pNumMsgs)
		return fail(ERR_NULL_PARAMETER, "pMsg or pNumMsgs is NULL");
	uint32_t N = *pNumMsgs;
	*pNumMsgs = 0;
	pthread_mutex_lock(&g.mu);
	int32_t rc;
	struct chan *c = chan_get(ChannelID, &rc);
	if (c && !N) {
		pthread_mutex_unlock(&g.mu);
		return STATUS_NOERROR;
	}
	for (uint32_t i = 0; c && !rc && i < N; i++)
		if (!(rc = msg_check(c, &pMsg[i], 0)) && c->kind == K_ISO15765 && !has_flow(c, &pMsg[i]))
			rc = fail(ERR_NO_FLOW_CONTROL, "no flow control filter matches message %u", i);
	if (rc) {
		pthread_mutex_unlock(&g.mu);
		return rc;
	}
	uint16_t word = c->word;
	int keep = c->loopback || c->kind == K_ISO15765;
	struct wait w = { .tx = 1 };
	uint8_t reply[64];
	w.buf = reply;
	w.cap = sizeof reply;
	wait_add(&w);
	uint64_t deadline = now_ms() + Timeout + 2000; /* DLL: device enforces Timeout, +2 s slack */
	uint32_t from = 0, queued = 0;

	for (;;) {
		w.done = 0;
		for (uint32_t i = from; i < N; i++) {
			const PASSTHRU_MSG *m = &pMsg[i];
			uint16_t min = N - i;
			if (keep && c->ntx < TXQ_MAX) {
				struct txpend *t = malloc(sizeof *t + m->DataSize);
				if (t) {
					*t = (struct txpend){ .tid = w.seq, .min = min, .txflags = m->TxFlags, .size = m->DataSize };
					memcpy(t->data, m->Data, m->DataSize);
					if (c->txtail)
						c->txtail->next = t;
					else
						c->tx = t;
					c->txtail = t;
					c->ntx++;
				}
			}
			uint8_t *b = malloc(0x18 + m->DataSize);
			if (!b) {
				rc = fail(ERR_FAILED, "out of memory");
				goto out;
			}
			hdr(b, 0x18, word, C_TX);
			put16(b + 6, w.seq);
			put16(b + 8, min);
			put32(b + 12, m->TxFlags);
			put32(b + 16, Timeout);
			put16(b + 20, m->DataSize);
			put16(b + 22, m->ExtraDataIndex);
			memcpy(b + 24, m->Data, m->DataSize);
			pthread_mutex_unlock(&g.mu);
			int err = send_frame(b, 0x18 + m->DataSize);
			pthread_mutex_lock(&g.mu);
			free(b);
			if (err) {
				rc = fail(ERR_DEVICE_NOT_CONNECTED, "write: %s", port_why);
				goto out;
			}
		}
		if (!wait_until(&w.done, deadline)) {
			rc = fail(ERR_DEVICE_NOT_CONNECTED, "no reply to transmit");
			goto out;
		}
		uint32_t st = get32(reply + 12);
		if (st == ST_QUEUED)
			queued = N;
		else if (st == ST_QUEUE_FULL)
			queued = N - get16(reply + 8);
		else if (st == ST_BUS_FAULT) { /* DLL: log, keep waiting for the indications */
			w.done = 0;
			continue;
		} else {
			rc = dev_err(reply, w.len);
			goto out;
		}
		if (!Timeout) {
			*pNumMsgs = queued;
			if (queued < N)
				rc = fail(ERR_BUFFER_FULL, "only queued %u of %u", queued, N);
			goto out;
		}
		if (queued == N)
			break;
		/* DLL: device queue full; wait for a TxDone, then resend the rest. */
		unsigned before = w.ndone;
		int progress = 0;
		struct timespec dl = at_ms(deadline);
		while (!(progress = w.ndone > before || w.failed) && !g.dead)
			if (pthread_cond_timedwait(&g.cv, &g.mu, &dl) == ETIMEDOUT)
				break;
		if (!progress || w.failed)
			break;
		from = queued;
	}
	struct timespec dl = at_ms(deadline);
	while (!w.alldone && !w.failed && !g.dead)
		if (pthread_cond_timedwait(&g.cv, &g.mu, &dl) == ETIMEDOUT)
			break;
	*pNumMsgs = w.alldone ? N : w.failed ? N - w.fail_min : w.ndone;
	if (*pNumMsgs < N)
		rc = w.failed ? fail(ERR_TIMEOUT, "only sent %u of %u (device code 0x%X)", *pNumMsgs, N, w.fail_code)
			      : fail(ERR_TIMEOUT, "only sent %u of %u", *pNumMsgs, N);
out:
	wait_del(&w);
	pthread_mutex_unlock(&g.mu);
	return rc;
}

J2534_API int32_t PassThruStartPeriodicMsg(uint32_t ChannelID, PASSTHRU_MSG *pMsg, uint32_t *pMsgID, uint32_t TimeInterval)
{
	if (!pMsg || !pMsgID)
		return fail(ERR_NULL_PARAMETER, "pMsg or pMsgID is NULL");
	pthread_mutex_lock(&g.mu);
	int32_t rc;
	struct chan *c = chan_get(ChannelID, &rc);
	int slot = -1;
	if (c && !(rc = msg_check(c, pMsg, 1))) {
		if (TimeInterval < 5 || TimeInterval > 65535)
			rc = fail(ERR_INVALID_TIME_INTERVAL, "TimeInterval %u not 5..65535", TimeInterval);
		for (int i = 0; !rc && i < NPER && slot < 0; i++)
			if (!c->per[i].id)
				slot = i;
		if (!rc && slot < 0)
			rc = fail(ERR_EXCEEDED_LIMIT, "only %d periodic messages per channel", NPER);
		if (!rc)
			c->per[slot].id = ~0u; /* reserve */
	}
	uint16_t word = c ? c->word : 0;
	pthread_mutex_unlock(&g.mu);
	if (rc)
		return rc;

	uint8_t b[0x19 + 12], r[64];
	size_t rn = sizeof r;
	hdr(b, sizeof b, word, C_ADD);
	put32(b + 12, OBJ_PERIODIC);
	put32(b + 16, TimeInterval);
	put32(b + 20, pMsg->TxFlags);
	b[24] = pMsg->DataSize;
	memcpy(b + 25, pMsg->Data, pMsg->DataSize);
	rc = xfer(b, 0x19 + pMsg->DataSize, r, &rn, REPLY_MS);
	if (!rc && rn < 24)
		rc = fail(ERR_FAILED, "short periodic reply");

	pthread_mutex_lock(&g.mu);
	if (rc || !c->used) {
		c->per[slot].id = 0;
	} else {
		struct periodic *p = &c->per[slot];
		*p = (struct periodic){ .id = ++g.next_id, .handle = get32(r + 20), .txflags = pMsg->TxFlags, .size = pMsg->DataSize };
		memcpy(p->data, pMsg->Data, p->size);
		*pMsgID = p->id;
	}
	pthread_mutex_unlock(&g.mu);
	return rc;
}

J2534_API int32_t PassThruStopPeriodicMsg(uint32_t ChannelID, uint32_t MsgID)
{
	pthread_mutex_lock(&g.mu);
	int32_t rc;
	struct chan *c = chan_get(ChannelID, &rc);
	struct periodic *p = NULL;
	for (int i = 0; c && i < NPER; i++)
		if (MsgID && c->per[i].id == MsgID)
			p = &c->per[i];
	if (c && !p)
		rc = fail(ERR_INVALID_MSG_ID, "invalid MsgID %u", MsgID);
	uint16_t word = c ? c->word : 0;
	uint32_t handle = p ? p->handle : 0;
	pthread_mutex_unlock(&g.mu);
	if (rc)
		return rc;
	rc = cmd(word, C_DEL, NULL, NULL, 2, OBJ_PERIODIC, handle);
	pthread_mutex_lock(&g.mu);
	if (!rc && p->id == MsgID)
		p->id = 0;
	pthread_mutex_unlock(&g.mu);
	return rc;
}

J2534_API int32_t PassThruStartMsgFilter(uint32_t ChannelID, uint32_t FilterType, PASSTHRU_MSG *pMaskMsg, PASSTHRU_MSG *pPatternMsg, PASSTHRU_MSG *pFlowControlMsg, uint32_t *pFilterID)
{
	if (!pFilterID || !pMaskMsg || !pPatternMsg)
		return fail(ERR_NULL_PARAMETER, "pMaskMsg, pPatternMsg or pFilterID is NULL");
	*pFilterID = 0;
	pthread_mutex_lock(&g.mu);
	int32_t rc;
	struct chan *c = chan_get(ChannelID, &rc);
	uint32_t n = pPatternMsg->DataSize, type = FilterType - 1, flowflags = 0;
	int slot = -1;
	if (!c)
		goto out;
	if (pMaskMsg->ProtocolID != c->proto || pPatternMsg->ProtocolID != c->proto)
		rc = fail(ERR_MSG_PROTOCOL_ID, "filter ProtocolID does not match the channel");
	else if (n < 1 || n > 12 || pMaskMsg->DataSize != n)
		rc = fail(ERR_INVALID_MSG, "mask/pattern DataSize must be equal and 1..12");
	else if (FilterType == PASS_FILTER || FilterType == BLOCK_FILTER) {
		if (pFlowControlMsg)
			rc = fail(ERR_INVALID_MSG, "pFlowControlMsg must be NULL for pass/block filters");
		else if (c->kind == K_ISO15765) /* DLL: only with CAN_MIXED_FORMAT */
			rc = fail(ERR_FAILED, "ISO15765 channels take flow control filters only");
	} else if (FilterType == FLOW_CONTROL_FILTER) {
		flowflags = pFlowControlMsg ? pFlowControlMsg->TxFlags : 0;
		uint32_t want = pPatternMsg->TxFlags & ISO15765_ADDR_TYPE ? 5 : 4;
		if (!pFlowControlMsg)
			rc = fail(ERR_NULL_PARAMETER, "pFlowControlMsg is NULL");
		else if (c->kind != K_ISO15765)
			rc = fail(ERR_FAILED, "flow control filters need an ISO15765 channel");
		else if (pFlowControlMsg->ProtocolID != c->proto)
			rc = fail(ERR_MSG_PROTOCOL_ID, "flow control ProtocolID does not match the channel");
		else if (n != want || pFlowControlMsg->DataSize != n)
			rc = fail(ERR_INVALID_MSG, "flow control filter DataSize must be %u", want);
		int count = 0;
		for (int i = 0; !rc && i < NFILT; i++) {
			const struct filter *f = &c->f[i];
			if (!f->id || f->type != OBJ_FLOW)
				continue;
			count++;
			if ((f->flags & CAN_29BIT_ID) == (flowflags & CAN_29BIT_ID) &&
			    (!memcmp(f->pat, pPatternMsg->Data, 4) || !memcmp(f->fc, pPatternMsg->Data, 4) ||
			     !memcmp(f->pat, pFlowControlMsg->Data, 4) || !memcmp(f->fc, pFlowControlMsg->Data, 4)))
				rc = fail(ERR_NOT_UNIQUE, "a flow control filter already uses that CAN id");
		}
		if (!rc && count >= 64)
			rc = fail(ERR_EXCEEDED_LIMIT, "only 64 flow control filters");
	} else
		rc = fail(ERR_FAILED, "invalid FilterType %u", FilterType);
	for (int i = 0; !rc && i < NFILT && slot < 0; i++)
		if (!c->f[i].id)
			slot = i;
	if (!rc && slot < 0)
		rc = fail(ERR_EXCEEDED_LIMIT, "too many filters");
	if (!rc)
		c->f[slot].id = ~0u; /* reserve */
out:;
	uint16_t word = c ? c->word : 0;
	pthread_mutex_unlock(&g.mu);
	if (rc)
		return rc;

	uint8_t b[0x14 + 24], r[64];
	size_t rn = sizeof r, len;
	hdr(b, sizeof b, word, C_ADD);
	put32(b + 12, type);
	if (FilterType == FLOW_CONTROL_FILTER) {
		put32(b + 16, flowflags);
		b[20] = pMaskMsg->Data[0]; /* DLL sends only the first mask byte */
		memcpy(b + 21, pPatternMsg->Data, n);
		memcpy(b + 26, pFlowControlMsg->Data, n);
		len = 0x1F;
	} else {
		put16(b + 16, pMaskMsg->TxFlags & CAN_29BIT_ID);
		b[18] = FilterType;
		b[19] = n;
		memcpy(b + 20, pMaskMsg->Data, n);
		memcpy(b + 20 + n, pPatternMsg->Data, n);
		len = 0x14 + 2 * n;
	}
	rc = xfer(b, len, r, &rn, REPLY_MS);
	if (!rc && rn < 24)
		rc = fail(ERR_FAILED, "short filter reply");

	pthread_mutex_lock(&g.mu);
	struct filter *f = &c->f[slot];
	if (rc || !c->used) {
		memset(f, 0, sizeof *f);
	} else {
		*f = (struct filter){ .id = ++g.next_id, .handle = get32(r + 20), .type = type, .n = n,
				      .flags = FilterType == FLOW_CONTROL_FILTER ? flowflags : pMaskMsg->TxFlags };
		memcpy(f->mask, pMaskMsg->Data, n);
		memcpy(f->pat, pPatternMsg->Data, n);
		if (pFlowControlMsg && FilterType == FLOW_CONTROL_FILTER)
			memcpy(f->fc, pFlowControlMsg->Data, n);
		*pFilterID = f->id;
	}
	pthread_mutex_unlock(&g.mu);
	return rc;
}

J2534_API int32_t PassThruStopMsgFilter(uint32_t ChannelID, uint32_t FilterID)
{
	pthread_mutex_lock(&g.mu);
	int32_t rc;
	struct chan *c = chan_get(ChannelID, &rc);
	struct filter *f = NULL;
	for (int i = 0; c && i < NFILT; i++)
		if (FilterID && c->f[i].id == FilterID)
			f = &c->f[i];
	if (c && !f)
		rc = fail(ERR_INVALID_FILTER_ID, "invalid FilterID %u", FilterID);
	uint16_t word = c ? c->word : 0;
	uint32_t type = f ? f->type : 0, handle = f ? f->handle : 0;
	pthread_mutex_unlock(&g.mu);
	if (rc)
		return rc;
	rc = cmd(word, C_DEL, NULL, NULL, 2, type, handle);
	pthread_mutex_lock(&g.mu);
	if (!rc && f->id == FilterID) {
		flow_abort(f);
		memset(f, 0, sizeof *f);
	}
	pthread_mutex_unlock(&g.mu);
	return rc;
}

/* The GM II has no programming-voltage supply; its only pin resource is
 * pin 15 short-to-ground (resource 0x81, re/04-ioctl.md §9). */
J2534_API int32_t PassThruSetProgrammingVoltage(uint32_t DeviceID, uint32_t PinNumber, uint32_t Voltage)
{
	if (DeviceID != DEVICE_ID || g.fd < 0)
		return fail(ERR_INVALID_DEVICE_ID, "invalid DeviceID %u", DeviceID);
	if (Voltage == VOLTAGE_OFF) {
		if (PinNumber != 15 || !g.gnd)
			return STATUS_NOERROR;
		int32_t rc = cmd(GND_WORD, C_PIN, NULL, NULL, 3, 0, 15, 0);
		if (!rc)
			g.gnd = 0;
		return rc;
	}
	if (Voltage != SHORT_TO_GROUND)
		return fail(ERR_PIN_INVALID, "no programming voltage on pin %u (this device has none)", PinNumber);
	if (PinNumber != 15)
		return fail(ERR_PIN_INVALID, "pin %u cannot be shorted to ground (only pin 15)", PinNumber);
	pthread_mutex_lock(&g.mu);
	int used = pin_used(0x0F00, NULL) && !g.gnd;
	pthread_mutex_unlock(&g.mu);
	if (used)
		return fail(ERR_PIN_INVALID, "pin 15 is in use by a channel");
	int32_t rc = cmd(GND_WORD, C_PIN, NULL, NULL, 3, 1, 15, 0);
	if (!rc)
		g.gnd = 1;
	return rc;
}

static void cpy80(char *dst, const char *src)
{
	snprintf(dst, 80, "%s", src);
}

J2534_API int32_t PassThruReadVersion(uint32_t DeviceID, char *pFirmwareVersion, char *pDllVersion, char *pApiVersion)
{
	if (!pFirmwareVersion || !pDllVersion || !pApiVersion)
		return fail(ERR_NULL_PARAMETER, "version buffer is NULL");
	if (DeviceID != DEVICE_ID || g.fd < 0)
		return fail(ERR_INVALID_DEVICE_ID, "invalid DeviceID %u", DeviceID);
	snprintf(pFirmwareVersion, 80, "%u.%u.%u.%u", g.fw >> 24, g.fw >> 16 & 0xFF, g.fw >> 8 & 0xFF, g.fw & 0xFF);
	cpy80(pDllVersion, DRIVER_VERSION);
	cpy80(pApiVersion, "04.04");
	return STATUS_NOERROR;
}

J2534_API int32_t PassThruGetLastError(char *pErrorDescription)
{
	if (!pErrorDescription)
		return ERR_NULL_PARAMETER;
	pthread_mutex_lock(&g.errmu);
	cpy80(pErrorDescription, g.err);
	pthread_mutex_unlock(&g.errmu);
	return STATUS_NOERROR;
}

/* J2534 config parameter -> device parameter, per channel kind (re/04-ioctl.md §2). */
static uint32_t dev_param(const struct chan *c, uint32_t p)
{
	if (p == DATA_RATE)
		return 0x04;
	if (c->kind == K_J1850)
		return 0;
	if (c->kind == K_KLINE) {
		int k9141 = c->proto == ISO9141 || c->proto == ISO9141_PS;
		switch (p) {
		case P1_MAX: return 0x07;
		case P2_MAX: return DP_P2_MAX;
		case P3_MIN: return 0x08;
		case P4_MIN: return 0x09;
		case W0: return k9141 ? 0x0A : 0;
		case W1: return 0x0B;
		case W2: return 0x0C;
		case W3: return 0x0D;
		case W4: return 0x50;
		case W5: return k9141 ? 0 : 0x0F;
		case TIDLE: return 0x10;
		case TINIL: return 0x11;
		case TWUP: return 0x12;
		case PARITY: return 0x13;
		case DATA_BITS: return 0x1F;
		case FIVE_BAUD_MOD: return 0x20;
		}
		return 0;
	}
	switch (p) {
	case BIT_SAMPLE_POINT: return 0x14;
	case SYNC_JUMP_WIDTH: return 0x15;
	case SW_CAN_HS_DATA_RATE: return c->sw ? 0x33 : 0;
	case SW_CAN_SPEEDCHANGE_ENABLE: return c->sw ? 0x34 : 0;
	case SW_CAN_RES_SWITCH: return c->sw ? 0x31 : 0;
	}
	if (c->kind != K_ISO15765)
		return 0;
	switch (p) {
	case ISO15765_BS: return 0x1B;
	case ISO15765_STMIN: return 0x1C;
	case BS_TX: return 0x1D;
	case STMIN_TX: return 0x1E;
	case ISO15765_WFT_MAX: return 0x21;
	case 0x2A: return 0x26; /* N_BR_MIN */
	case 0x2B: return 0x22; /* ISO15765_PAD_VALUE */
	case 0x2C: return 0x23; /* N_AS_MAX */
	case 0x2D: return 0x24; /* N_AR_MAX */
	case 0x2E: return 0x25; /* N_BS_MAX */
	case 0x2F: return 0x28; /* N_CR_MAX */
	case 0x30: return 0x27; /* N_CS_MIN */
	}
	return 0;
}

static int32_t config(uint32_t ChannelID, int set, SCONFIG_LIST *l)
{
	if (!l || (!l->ConfigPtr && l->NumOfParams))
		return fail(ERR_NULL_PARAMETER, "SCONFIG_LIST is NULL");
	for (uint32_t i = 0; i < l->NumOfParams; i++) {
		SCONFIG *s = &l->ConfigPtr[i];
		pthread_mutex_lock(&g.mu);
		int32_t rc;
		struct chan *c = chan_get(ChannelID, &rc);
		if (!c && rc == ERR_PIN_INVALID && s->Parameter == J1962_PINS) {
			c = &g.ch[ChannelID - CHAN_BASE];
			rc = STATUS_NOERROR;
		}
		if (!c) {
			pthread_mutex_unlock(&g.mu);
			return rc;
		}
		uint32_t dp = dev_param(c, s->Parameter);
		uint16_t word = c->word;
		switch (s->Parameter) {
		case LOOPBACK:
			if (set && s->Value > 1)
				rc = fail(ERR_INVALID_IOCTL_VALUE, "LOOPBACK must be 0 or 1");
			else if (set)
				c->loopback = s->Value;
			else
				s->Value = c->loopback;
			pthread_mutex_unlock(&g.mu);
			break;
		case CAN_MIXED_FORMAT:
			if (c->kind != K_ISO15765)
				rc = fail(ERR_NOT_SUPPORTED, "CAN_MIXED_FORMAT needs an ISO15765 channel");
			else if (set && s->Value)
				rc = fail(ERR_NOT_SUPPORTED, "CAN_MIXED_FORMAT %u not supported", s->Value);
			else if (!set)
				s->Value = 0;
			pthread_mutex_unlock(&g.mu);
			break;
		case J1962_PINS:
			if (!c->ps)
				rc = fail(ERR_FAILED, "J1962_PINS is only valid for *_PS protocols");
			else if (!set)
				s->Value = c->pins == 0xFFFF ? 0 : c->pins;
			pthread_mutex_unlock(&g.mu);
			if (!rc && set) {
				pthread_mutex_lock(&g.life);
				rc = c->pins ? fail(ERR_CHANNEL_IN_USE, "channel is already assigned to pins") : chan_open(c, s->Value);
				pthread_mutex_unlock(&g.life);
			}
			break;
		default:
			pthread_mutex_unlock(&g.mu);
			if (!dp)
				rc = fail(ERR_NOT_SUPPORTED, "parameter 0x%X not supported on protocol 0x%X", s->Parameter, c->proto);
			else if (set) {
				rc = set_value(word, dp, s->Value);
				pthread_mutex_lock(&g.mu);
				if (!rc && s->Parameter == DATA_BITS)
					c->bits7 = s->Value == 1;
				if (!rc && s->Parameter == DATA_RATE)
					c->baud = s->Value;
				pthread_mutex_unlock(&g.mu);
			} else
				rc = get_value(word, dp, &s->Value);
		}
		if (rc)
			return rc;
	}
	return STATUS_NOERROR;
}

static int32_t fast_init(struct chan *c, const PASSTHRU_MSG *in, PASSTHRU_MSG *out)
{
	if (!in)
		return fail(ERR_NULL_PARAMETER, "FAST_INIT needs pInput");
	int32_t rc = msg_check(c, in, 0);
	if (rc)
		return rc;
	uint8_t *b = calloc(1, 0x20 + in->DataSize), *r = malloc(0x1400);
	size_t rn = 0x1400;
	if (!b || !r) {
		rc = fail(ERR_FAILED, "out of memory");
		goto out;
	}
	hdr(b, 0x20, c->word, C_IOCTL);
	put32(b + 12, IO_FAST_INIT);
	put32(b + 16, out != NULL); /* response wanted */
	put32(b + 24, 8000);        /* DLL constant (device-side timeout, ms) */
	put16(b + 28, in->DataSize);
	memcpy(b + 32, in->Data, in->DataSize);
	if ((rc = xfer(b, 0x20 + in->DataSize, r, &rn, REPLY_MS)) || !out)
		goto out;
	/* Reply: [20] rx status [24] timestamp [28] size incl. checksum [30] size [32] data, checksum */
	uint32_t size = rn >= 32 ? get16(r + 28) : 0, n = rn >= 32 ? get16(r + 30) : 0;
	if (!n || 32 + size > rn || n > size || n > PASSTHRU_MSG_DATA_SIZE) {
		rc = fail(ERR_FAILED, "FAST_INIT: no valid response");
		goto out;
	}
	if (size > n && !(c->flags & ISO9141_NO_CHECKSUM)) {
		uint8_t s = 0;
		for (uint32_t i = 0; i < n; i++)
			s += r[32 + i];
		if (s != r[32 + n]) {
			rc = fail(ERR_FAILED, "FAST_INIT: response checksum mismatch");
			goto out;
		}
	}
	memset(out, 0, offsetof(PASSTHRU_MSG, Data));
	out->ProtocolID = c->proto;
	out->Timestamp = get32(r + 24);
	out->DataSize = out->ExtraDataIndex = n;
	memcpy(out->Data, r + 32, n);
out:
	free(b);
	free(r);
	return rc;
}

static int32_t five_baud_init(struct chan *c, const SBYTE_ARRAY *in, SBYTE_ARRAY *out)
{
	if (!in || !in->BytePtr || !out || !out->BytePtr)
		return fail(ERR_NULL_PARAMETER, "FIVE_BAUD_INIT needs pInput and pOutput");
	if (in->NumOfBytes != 1)
		return fail(ERR_INVALID_IOCTL_VALUE, "FIVE_BAUD_INIT takes one address byte");
	uint8_t b[0x11], r[256];
	size_t rn = sizeof r;
	hdr(b, sizeof b, c->word, C_IOCTL);
	put32(b + 12, IO_FIVE_BAUD);
	b[16] = in->BytePtr[0];
	int32_t rc = xfer_raw(b, sizeof b, r, &rn, REPLY_MS);
	if (rc)
		return rc;
	uint32_t st = rn >= 16 ? get32(r + 12) : 0;
	if (st && st != ST_INIT_TIMEOUT && st != ST_FIVE_BAUD_FAILED)
		return dev_err(r, rn);
	/* [20] count of bytes seen: address echo, sync, KB1, KB2 ... from [24] */
	uint32_t n = rn >= 24 ? get32(r + 20) : 0;
	static const char *why[] = { "could not transmit address", "no response", "sync byte but no keywords", "only one keyword" };
	if (n < 4 || rn < 28)
		return fail(ERR_FAILED, "FIVE_BAUD_INIT: %s", why[n < 4 ? n : 3]);
	uint32_t k = out->NumOfBytes < 2 ? out->NumOfBytes : 2;
	memcpy(out->BytePtr, r + 26, k);
	out->NumOfBytes = k;
	return st ? fail(ERR_FAILED, "FIVE_BAUD_INIT failed (0x%X) despite both keywords", st) : STATUS_NOERROR;
}

J2534_API int32_t PassThruIoctl(uint32_t ChannelID, uint32_t IoctlID, void *pInput, void *pOutput)
{
	int32_t rc;
	switch (IoctlID) {
	case READ_VBATT:
	case READ_PROG_VOLTAGE: {
		if (!pOutput)
			return fail(ERR_NULL_PARAMETER, "pOutput is NULL");
		if (g.fd < 0)
			return fail(ERR_DEVICE_NOT_CONNECTED, "device not open");
		/* ponytail: raw mV; the DLL rounds to 100 mV */
		return get_value(DEV_WORD, IoctlID == READ_VBATT ? DP_VBATT : DP_PROG_VOLTAGE, pOutput);
	}
	case GET_CONFIG:
	case SET_CONFIG:
		return config(ChannelID, IoctlID == SET_CONFIG, pInput);
	}

	pthread_mutex_lock(&g.mu);
	struct chan *c = chan_get(ChannelID, &rc);
	struct chan copy = c ? *c : (struct chan){ 0 };
	pthread_mutex_unlock(&g.mu);
	if (!c)
		return rc;

	switch (IoctlID) {
	case FIVE_BAUD_INIT:
	case FAST_INIT:
		if (copy.kind != K_KLINE)
			return fail(ERR_INVALID_IOCTL_ID, "only valid on K-line channels");
		return IoctlID == FAST_INIT ? fast_init(&copy, pInput, pOutput) : five_baud_init(&copy, pInput, pOutput);
	case CLEAR_TX_BUFFER:
		return cmd(copy.word, C_IOCTL, NULL, NULL, 1, IO_CLEAR_TX);
	case CLEAR_RX_BUFFER:
		rc = cmd(copy.word, C_IOCTL, NULL, NULL, 1, IO_CLEAR_RX);
		pthread_mutex_lock(&g.mu);
		while (c->head) {
			struct rxmsg *m = c->head;
			c->head = m->next;
			free(m);
		}
		c->tail = NULL;
		c->n = 0;
		for (int i = 0; i < NFILT; i++)
			flow_abort(&c->f[i]);
		pthread_mutex_unlock(&g.mu);
		return rc;
	case CLEAR_PERIODIC_MSGS:
		if (!(rc = cmd(copy.word, C_CLEAR, NULL, NULL, 1, OBJ_PERIODIC))) {
			pthread_mutex_lock(&g.mu);
			memset(c->per, 0, sizeof c->per);
			pthread_mutex_unlock(&g.mu);
		}
		return rc;
	case CLEAR_MSG_FILTERS: {
		static const uint32_t canl[] = { OBJ_PASS, OBJ_BLOCK }, isol[] = { OBJ_FLOW };
		const uint32_t *types = copy.kind == K_ISO15765 ? isol : canl;
		int nt = copy.kind == K_ISO15765 ? 1 : 2;
		for (int t = 0; t < nt; t++) {
			if ((rc = cmd(copy.word, C_CLEAR, NULL, NULL, 1, types[t])))
				return rc;
			pthread_mutex_lock(&g.mu);
			for (int i = 0; i < NFILT; i++)
				if (c->f[i].id && c->f[i].type == types[t]) {
					flow_abort(&c->f[i]);
					memset(&c->f[i], 0, sizeof c->f[i]);
				}
			pthread_mutex_unlock(&g.mu);
		}
		return STATUS_NOERROR;
	}
	case SW_CAN_HS:
	case SW_CAN_NS:
		if (!copy.sw)
			return fail(ERR_INVALID_IOCTL_ID, "only valid on SW_CAN_PS / SW_ISO15765_PS");
		return set_value(copy.word, DP_SWCAN_MODE, IoctlID == SW_CAN_HS);
	}
	return fail(ERR_INVALID_IOCTL_ID, "IoctlID 0x%X not supported", IoctlID);
}
