// SPDX-License-Identifier: GPL-2.0
/*
 * /dev/rfspi for the Logitech Harmony Hub (AR9330) on Linux 6.x: the CC2544 RF transceiver of
 * the Harmony remotes, on the SPI bus it shares with the NOR flash (chip select GPIO 8).
 * Also the screen remotes (DA850, "logitech,harmony-remote-cc2544"): see the remote variant below.
 * It keeps the interface of the stock 2.6.31 module cc2544.ko that hub_rf uses
 * (payload/source/rf_spi.c):
 *
 *   write  one frame to the CC2544 (full duplex: a frame the CC2544 sends at the same time is
 *          queued for read); returns 0, as the stock driver did
 *   read   blocks until a frame is queued, returns it whole (its length from the first byte)
 *
 * Transfer, as cc2544.ko cc2544_spi_readwrite: wait until the ready line (GPIO 6) is low, chip
 * select low, 20 us, then bytes in SPI mode 0, 5 us apart. The first byte the CC2544 sends gives
 * the frame length (table below); max(write length, frame length) bytes are clocked. The CC2544
 * raises its interrupt line (GPIO 14, level high) when it has a frame: the threaded handler
 * clocks it out with zeros. The SPI bus is held for the whole frame, so no flash access can come
 * between its bytes.
 *
 * A write of 64 bytes B5 <remote, from 1> <61 bytes> 00 is a large frame for the ring of a CC2544 with
 * the bursts of the patched Hub CC2544 firmware. It returns 64, or -EAGAIN: no room; remote 0 asks only
 * whether the CC2544 has them (-EOPNOTSUPP: no).
 *
 * GPIO 15 is the CC2544's reset (active low). The probe drives it high, as the stock module did:
 * the same line also resets the CSR8811 Bluetooth chip, which needs it high too.
 */
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define MAX_FRAME	64	/* and what each large frame takes of an exchange */
#define DRAIN_MAX	32	/* frames read per interrupt (thread drain loop) */
#define READY_WAIT_MS	1000

#define REMOTE_FRAME	32	/* remote variant: every transfer clocks 32 bytes */
#define LARGE_FRAME	0x21	/* first byte of a frame of 63 bytes: the burst loop of tools/cc2544 */
#define LARGE_LEN	63
#define LARGE_MAX	7	/* so many at once: the first byte says how many (0x21: one) */
#define MAX_XFER	(LARGE_MAX * MAX_FRAME)

struct frame {
	u8 len;
	u8 data[MAX_FRAME];
};

/*
 * The remote's stock cc2544.ko (2.6.37, same source as the Hub's) differs only in the transfer:
 * SPI mode 3 at 1 MHz, no chip select delay, and one 32-byte full-duplex transfer per frame
 * (the frame length table still sorts what comes in). Its GPIOs: reset 15, interrupt / debug
 * clock 11 (rising edge), ready / debug data 14.
 */
struct cc2544_variant {
	u32 mode;
	unsigned int ring;	/* frames waiting for read */
	u32 cs_setup_us;
	bool whole_frame;	/* a REMOTE_FRAME-byte exchange, not sized by the first byte */
	bool reset_in_sleep;	/* in reset, its lines low, while the system sleeps and at shutdown */
	bool mask_irq_in_handler; /* level-like IRQ (ath79 handle_simple_irq): mask while thread runs */
};

static const struct cc2544_variant hub_variant = {
	.mode = SPI_MODE_0, .ring = 128, .cs_setup_us = 20, .mask_irq_in_handler = true,
};
/* remote: the CC2544 needs time after chip select before its first byte, and between bytes to
 * load the next one. The stock 2.6.37 driver gave both by taking an interrupt per byte; 6.18
 * clocks the 32 bytes back to back, and the frames came late (4 to 11 bytes, first byte lost)
 * or with doubled bytes (11 11 ff b5 03 03 ...), so the long replies (0x11) and the Hub's
 * frames were lost */
static const struct cc2544_variant remote_variant = {
	/* hub_rf sends up to 640 frames ahead */
	.mode = SPI_MODE_3, .ring = 1024, .whole_frame = true, .reset_in_sleep = true,
};

/* remote only. The CC2544 cannot fetch the next frame from the Hub while its chip select is low,
 * so the time of an exchange limits the transfer speed. The frame goes out as one transfer; the
 * controller driver makes the pause between bytes (kernel6_remote/patches/0008). */
static unsigned int remote_hz = 4000000;	/* the CC2544's limit: every frame is damaged at 5 MHz */
module_param(remote_hz, uint, 0644);
MODULE_PARM_DESC(remote_hz, "remote: SPI clock (0: spi-max-frequency of the device tree)");
static unsigned int remote_gap_ns = 2500;	/* clean down to 800 */
module_param(remote_gap_ns, uint, 0644);
MODULE_PARM_DESC(remote_gap_ns, "remote: pause between two bytes");
/* A frame of ours goes slower: at 4 MHz the CC2544 slipped a bit in about one of 1000 key frames
 * (Harmony Elite), at 2 MHz in none of 3000. */
#define REMOTE_TX_HZ		2000000U
#define REMOTE_TX_GAP_NS	5000U
static unsigned int remote_wake_us = 200;
module_param(remote_wake_us, uint, 0644);
MODULE_PARM_DESC(remote_wake_us, "remote: longest wait for the CC2544 to wake after chip select");
static unsigned int remote_settle_us = 20;
module_param(remote_settle_us, uint, 0644);
MODULE_PARM_DESC(remote_settle_us, "remote: from the CC2544's wake signal to the first byte");

struct cc2544 {
	struct spi_device *spi;
	const struct cc2544_variant *var;
	struct gpio_desc *ready;
	struct mutex xfer_lock;		/* one transfer at a time */
	spinlock_t q_lock;
	wait_queue_head_t rx_wait;
	struct frame *q;		/* var->ring */
	unsigned int q_head, q_tail;	/* q_head == q_tail: empty */
	unsigned long q_dropped;	/* frames dropped on a full ring */
	unsigned int bad_0xff;		/* consecutive 0xff first-byte reads (#1146) */
	atomic_t users;
	struct miscdevice misc;
	struct gpio_desc *dc;		/* the interrupt line, read by the threaded handler */
	struct gpio_desc *reset;	/* active low */
	void __iomem *regs;		/* the SPI controller, see hub_large() and remote_direct_xfer() */
	unsigned int hz;		/* remote: the clock that the controller is set to, 0: not known */
	u8 session;			/* Hub: of the large frames, 1 to 15 */
	unsigned long large_at;		/* jiffies of the last one that the CC2544 took */
	unsigned long limit_at;		/* jiffies of the next hub_limit() */
	unsigned long resume_until;	/* jiffies until which a 0xff wake read is silent */
	/* under xfer_lock; too big for the kernel stack */
	struct spi_transfer t[MAX_FRAME];
	u8 txb[MAX_XFER];
	u8 rxb[MAX_XFER];
};

/* frame length announced by the first byte the CC2544 sends (cc2544.ko) */
static int frame_len(u8 id)
{
	switch (id) {
	case 0x01: case 0x02: case 0x10: return 7;
	case 0x03: return 4;
	case 0x04: case 0x08: return 1;
	case 0x11: return 20;
	case 0x12: return 30;
	case 0x20: return 32;
	}
	return 0;
}

/* 0xff as the first byte, read after read: the chip hangs. Any other answer starts the count again. */
static void count_first_byte(struct cc2544 *c, u8 id)
{
	c->bad_0xff = id == 0xff ? c->bad_0xff + 1 : 0;
}

static void queue_frame(struct cc2544 *c, const u8 *data, int len)
{
	unsigned long flags;
	unsigned int next;
	unsigned long dropped = 0;

	spin_lock_irqsave(&c->q_lock, flags);
	next = (c->q_head + 1) % c->var->ring;
	if (next == c->q_tail) {	/* full: drop the oldest */
		c->q_tail = (c->q_tail + 1) % c->var->ring;
		dropped = ++c->q_dropped;
	}
	c->q[c->q_head].len = len;
	memcpy(c->q[c->q_head].data, data, len);
	c->q_head = next;
	spin_unlock_irqrestore(&c->q_lock, flags);
	if (dropped)
		dev_warn_ratelimited(&c->spi->dev, "rx ring full, oldest frame dropped (%lu total)\n",
				     dropped);
	wake_up_interruptible(&c->rx_wait);
}

/* bytes of the large frames that an exchange with this first byte holds, else 0 */
static int large_size(u8 first)
{
	return first >= LARGE_FRAME && first < LARGE_FRAME + LARGE_MAX ? (first - LARGE_FRAME + 1) * MAX_FRAME : 0;
}

/* Remote: one REMOTE_FRAME-byte exchange. Chip select interrupts the CC2544, which may sleep
 * (firmware 72.00, 0x297a): it takes its ready line high once its clock runs, loads its first byte
 * and takes the interrupt line low. With a frame to read that is the signal to start; without one
 * the ready line (low before) is, and the first byte follows it. */
static int remote_xfer(struct cc2544 *c, int n, bool tx)
{
	struct spi_controller *ctlr = c->spi->controller;
	struct spi_transfer *t = c->t;
	struct spi_message m;
	unsigned int us;
	bool frame;
	int ret;

	spi_bus_lock(ctlr);
	frame = gpiod_get_value_cansleep(c->dc);
	/* no bytes: chip select goes low and stays low */
	memset(t, 0, sizeof(*t));
	t->cs_change = 1;
	spi_message_init_with_transfers(&m, t, 1);
	ret = spi_sync_locked(c->spi, &m);
	if (ret)
		goto unlock;
	for (us = 0; us < remote_wake_us; us += 2) {
		if (frame ? !gpiod_get_value_cansleep(c->dc) : gpiod_get_value_cansleep(c->ready))
			break;
		udelay(2);
	}
	udelay(frame ? 2 : min(remote_settle_us, 1000U));

	memset(t, 0, sizeof(*t));
	t->tx_buf = c->txb;
	t->rx_buf = c->rxb;
	t->len = n;
	t->speed_hz = tx && remote_hz > REMOTE_TX_HZ ? REMOTE_TX_HZ : remote_hz;
	t->word_delay.value = tx ? REMOTE_TX_GAP_NS : min(remote_gap_ns, 10000U);
	t->word_delay.unit = SPI_DELAY_UNIT_NSECS;
	t->cs_change = 1;	/* stays low: a large frame goes on */
	spi_message_init_with_transfers(&m, t, 1);
	ret = spi_sync_locked(c->spi, &m);
	us = ret ? 0 : large_size(c->rxb[0]);
	us = us ? us - n : 0;
	t->tx_buf = us ? c->txb + n : NULL;
	t->rx_buf = us ? c->rxb + n : NULL;
	t->len = us;
	t->cs_change = 0;
	spi_message_init_with_transfers(&m, t, 1);
	us = spi_sync_locked(c->spi, &m);
	if (!ret)
		ret = us;
unlock:
	spi_bus_unlock(ctlr);
	return ret;
}

/* The Hub's SPI controller (drivers/spi/spi-ath79.c): a register write per clock edge */
#define ATH79_IOC	0x08
#define ATH79_IOC_DO	BIT(0)
#define ATH79_IOC_CLK	BIT(8)
#define ATH79_RDS	0x0c

#define HUB_LARGE	0x2d	/* first byte of the exchange */
#define HUB_LARGE_HEAD	4	/* bytes with a pause after them; the CC2544 answers in the third */
#define HUB_LARGE_ROOM	0xa0	/* + free slots, 7 for more */
#define HUB_LARGE_BODY	61
#define HUB_ENTRY_SIZE	29	/* the CC2544's record of one remote */
#define HUB_LIMIT_HIGH	0x00c7	/* in the first one */

static u8 hub_direct_byte(void __iomem *regs, u32 ioc, u8 b)
{
	u32 out;
	int i;

	for (i = 7; i >= 0; i--) {
		out = ioc | ((b >> i) & 1);
		/* the read makes each edge last some 150 ns: the writes alone clock too fast for the CC2544 */
		writel_relaxed(out, regs + ATH79_IOC);
		readl_relaxed(regs + ATH79_RDS);
		writel_relaxed(out | ATH79_IOC_CLK, regs + ATH79_IOC);
		readl_relaxed(regs + ATH79_RDS);
	}
	writel_relaxed(out, regs + ATH79_IOC);
	return readl_relaxed(regs + ATH79_RDS);
}

/* the same without the answer, for the bytes after the head: with one read per bit a frame takes 170 us, not 225 */
static void hub_direct_send(void __iomem *regs, u32 ioc, u8 b)
{
	u32 out;
	int i;

	for (i = 7; i >= 0; i--) {
		out = ioc | ((b >> i) & 1);
		writel_relaxed(out, regs + ATH79_IOC);
		readl_relaxed(regs + ATH79_RDS);
		writel_relaxed(out | ATH79_IOC_CLK, regs + ATH79_IOC);
	}
	writel_relaxed(ioc, regs + ATH79_IOC);
	readl_relaxed(regs + ATH79_RDS);
}

/*
 * The CC2544 leaves the channel when a remote is silent for the time that the remote gave plus 12 ms,
 * 13 ms in all: a short disturbance then ends a transfer for a second. Writes the high byte of this
 * limit (269 ms). Each status frame of the remote sets it anew, so this comes again and again.
 */
static void hub_limit(struct cc2544 *c, struct gpio_desc *cs, u32 ioc, u8 entry)
{
	u16 at = HUB_LIMIT_HIGH + HUB_ENTRY_SIZE * entry;
	u8 b[] = { HUB_LARGE, 0xff, 0x80 | at >> 8, at, 1 };
	int i;

	udelay(30);
	gpiod_set_value(cs, 1);
	udelay(c->var->cs_setup_us);
	for (i = 0; i < ARRAY_SIZE(b); i++) {
		hub_direct_byte(c->regs, ioc, b[i]);
		udelay(8);
	}
	gpiod_set_value(cs, 0);
	c->limit_at = jiffies + msecs_to_jiffies(10);
}

/* A large frame, not by the SPI core: that takes some 10 us per byte. The core drives the same
 * registers, and only with the bus locked. */
static int hub_large(struct cc2544 *c, const u8 *rec)
{
	struct gpio_desc *cs = spi_get_csgpiod(c->spi, 0);
	u8 head[HUB_LARGE_HEAD] = { HUB_LARGE };
	bool frame;
	u32 ioc;
	int i, ret;

	if (!c->regs || !cs)
		return -EOPNOTSUPP;
	mutex_lock(&c->xfer_lock);
	ret = -EAGAIN;
	if (gpiod_get_value_cansleep(c->ready))
		goto out;
	/* what the last transfer left in the CC2544 goes when it takes nothing for so long */
	if (time_after(jiffies, c->large_at + HZ / 2)) {
		c->session = c->session % 15 + 1;
		c->large_at = jiffies;
	}
	if (rec[1])
		head[1] = c->session << 4 | (rec[1] - 1);

	spi_bus_lock(c->spi->controller);
	preempt_disable();
	frame = gpiod_get_value(c->dc);
	/* the question reads 4 bytes, and the stock code may drop the rest of a waiting frame: after it */
	if (frame && !rec[1])
		goto unlock;
	ioc = readl_relaxed(c->regs + ATH79_IOC) & ~(ATH79_IOC_DO | ATH79_IOC_CLK);
	gpiod_set_value(cs, 1);
	udelay(c->var->cs_setup_us);
	for (i = 0; i < HUB_LARGE_HEAD; i++) {
		head[i] = hub_direct_byte(c->regs, ioc, head[i]);
		udelay(5);
	}
	if ((head[2] & ~7) != HUB_LARGE_ROOM) {
		if (!frame)
			ret = -EOPNOTSUPP;
	} else if (!rec[1]) {
		ret = MAX_FRAME;
	} else if (head[2] & 7) {
		for (i = 0; i < HUB_LARGE_BODY; i++)
			hub_direct_send(c->regs, ioc, rec[2 + i]);
		c->large_at = jiffies;
		ret = MAX_FRAME;
	}
	gpiod_set_value(cs, 0);
	if (rec[1] && ret == MAX_FRAME && time_after_eq(jiffies, c->limit_at))
		hub_limit(c, cs, ioc, rec[1] - 1);
unlock:
	preempt_enable();
	spi_bus_unlock(c->spi->controller);
out:
	mutex_unlock(&c->xfer_lock);
	return ret;
}

/* The remote's SPI controller (drivers/spi/spi-davinci.c) */
#define SPIGCR1		0x04
#define SPIGCR1_ENABLE	BIT(24)
#define SPIGCR1_POWERDOWN BIT(8)
#define SPIDAT1		0x3c
#define SPIDAT1_CSHOLD	BIT(28)
#define SPIDAT1_CS(n)	((0xffU & ~BIT(n)) << 16)
#define SPIDAT1_CS_NONE	(0xffU << 16)
#define SPIBUF		0x40
#define SPIBUF_RXEMPTY	BIT(31)
#define SPIBUF_TXFULL	BIT(29)

/* a pause before each byte: the stock code of the CC2544 loads the next one by its processor */
static int remote_direct_bytes(struct cc2544 *c, u32 dat1, int from, int to)
{
	unsigned int gap = min(remote_gap_ns, 10000U);
	int i, spin;
	u32 buf;

	for (i = from; i < to; i++) {
		if (i)
			ndelay(gap);
		writel_relaxed(dat1 | c->txb[i], c->regs + SPIDAT1);
		for (spin = 0; (buf = readl_relaxed(c->regs + SPIBUF)) & SPIBUF_RXEMPTY; spin++)
			if (spin > 10000)
				return -EIO;
		c->rxb[i] = buf;
	}
	return 0;
}

/* no pause: large frames come by the CC2544's DMA. Two bytes ahead of what came keep the clock running. */
static int remote_direct_stream(struct cc2544 *c, u32 dat1, int from, int to)
{
	int tx = from, rx = from, spin = 0;
	u32 buf;

	while (rx < to) {
		buf = readl_relaxed(c->regs + SPIBUF);
		if (!(buf & SPIBUF_RXEMPTY)) {
			c->rxb[rx++] = buf;
			spin = 0;
		} else if (++spin > 10000) {
			return -EIO;
		}
		if (tx < to && tx - rx < 2 && !(buf & SPIBUF_TXFULL))
			writel_relaxed(dat1 | c->txb[tx++], c->regs + SPIDAT1);
	}
	return 0;
}

/* The exchange of remote_xfer() without the SPI core, whose three transfers took longer than the bits
 * of the frame (388 us for a large frame, 261 us here; at 1000 frames/s that is most of the processor).
 * The CC2544 is alone on its bus. The core sets the controller up, with the first exchange. */
static int remote_direct_xfer(struct cc2544 *c, int n)
{
	u32 dat1 = SPIDAT1_CSHOLD | SPIDAT1_CS(spi_get_chipselect(c->spi, 0));
	u32 gcr1;
	unsigned int us;
	bool frame;
	int ret, size;

	spi_bus_lock(c->spi->controller);
	/* the CC2544's processor waits for the end of a small exchange, and its radio loses frames meanwhile */
	preempt_disable();
	frame = gpiod_get_value(c->dc);
	gcr1 = readl_relaxed(c->regs + SPIGCR1);
	writel_relaxed(gcr1 & ~SPIGCR1_POWERDOWN, c->regs + SPIGCR1);
	writel_relaxed((gcr1 & ~SPIGCR1_POWERDOWN) | SPIGCR1_ENABLE, c->regs + SPIGCR1);
	writew_relaxed(dat1 >> 16, c->regs + SPIDAT1 + 2);
	for (us = 0; us < remote_wake_us; us += 2) {
		if (frame ? !gpiod_get_value(c->dc) : gpiod_get_value(c->ready))
			break;
		udelay(2);
	}
	udelay(frame ? 2 : min(remote_settle_us, 1000U));
	ret = remote_direct_bytes(c, dat1, 0, 1);
	size = ret ? 0 : large_size(c->rxb[0]);
	if (size)
		ret = remote_direct_stream(c, dat1, 1, size);
	else if (!ret)
		ret = remote_direct_bytes(c, dat1, 1, n);
	writew_relaxed(SPIDAT1_CS_NONE >> 16, c->regs + SPIDAT1 + 2);
	writel_relaxed(gcr1, c->regs + SPIGCR1);
	preempt_enable();
	spi_bus_unlock(c->spi->controller);
	return ret;
}

/* One frame exchange. tx may be NULL (read on interrupt). Returns the received frame length
 * (0: none) or a negative error. */
static int cc2544_xfer(struct cc2544 *c, const u8 *tx, int tx_len)
{
	struct spi_controller *ctlr = c->spi->controller;
	struct spi_transfer *t = c->t;
	u8 *txb = c->txb, *rxb = c->rxb;
	struct spi_message m;
	unsigned long end;
	int rx_len, n, i, ret;

	if (tx_len > MAX_FRAME)
		return -EINVAL;
	mutex_lock(&c->xfer_lock);
	/* a read on interrupt: a write that held the lock may have taken the frame out already */
	if (!tx && !gpiod_get_value_cansleep(c->dc)) {
		ret = 0;
		goto out;
	}
	memset(txb, 0, sizeof(c->txb));
	if (tx)
		memcpy(txb, tx, tx_len);

	/* remote: the ready line says that the CC2544 has room for a frame of ours. It goes low on the
	 * CC2544's next 0.95 ms tick only, and a read (the zeros are no frame) has no use for it. */
	if (c->var->whole_frame && !tx)
		goto ready;
	end = jiffies + msecs_to_jiffies(READY_WAIT_MS);
	while (gpiod_get_value_cansleep(c->ready)) {
		if (time_after(jiffies, end)) {
			ret = -EIO;
			goto out;
		}
		if (c->var->whole_frame)
			usleep_range(20, 50);
		else
			usleep_range(500, 1000);
	}

ready:
	if (c->var->whole_frame) {
		n = max(tx_len, REMOTE_FRAME);
		/* reads only: a frame of ours goes slower, and without the SPI core's delays 1 in 100 was lost */
		if (!tx && c->hz && c->hz == remote_hz) {
			ret = remote_direct_xfer(c, n);
			if (ret)
				c->hz = 0;
		} else {
			ret = remote_xfer(c, n, tx);
			c->hz = ret || tx ? 0 : remote_hz;
		}
		rx_len = ret ? 0 : frame_len(rxb[0]);
		if (!ret)
			count_first_byte(c, rxb[0]);
		if (!ret && large_size(rxb[0])) {
			for (i = 0; i < large_size(rxb[0]) && atomic_read(&c->users); i += MAX_FRAME) {
				u8 first = LARGE_FRAME;

				swap(rxb[i], first);
				queue_frame(c, rxb + i, LARGE_LEN);
				rxb[i] = first;
			}
			ret = LARGE_LEN;
			goto out;
		}
		if (!ret && !rx_len && rxb[0] &&
		    !(rxb[0] == 0xff && time_before(jiffies, c->resume_until)))
			dev_warn_ratelimited(&c->spi->dev, "frame length 0x%02x unknown\n", rxb[0]);
		/* the Hub's offer of a burst is for the CC2544 only */
		if (rxb[0] == 0x20 && rxb[2] == 0x13 && rxb[3] == 0x4E)
			rx_len = 0;
		goto done;
	}

	spi_bus_lock(ctlr);
	/* first byte: chip select stays low after it (cs_change on the last transfer) */
	memset(t, 0, sizeof(c->t));
	t[0].tx_buf = txb;
	t[0].rx_buf = rxb;
	t[0].len = 1;
	t[0].delay.value = 5;
	t[0].delay.unit = SPI_DELAY_UNIT_USECS;
	t[0].cs_change = 1;
	spi_message_init_with_transfers(&m, t, 1);
	ret = spi_sync_locked(c->spi, &m);
	if (ret)
		goto unlock;

	rx_len = frame_len(rxb[0]);
	count_first_byte(c, rxb[0]);
	if (!rx_len && rxb[0])
		dev_warn_ratelimited(&c->spi->dev, "frame length 0x%02x unknown\n", rxb[0]);
	n = max(rx_len, tx_len);
	if (n > 1) {
		memset(t, 0, sizeof(c->t));
		for (i = 1; i < n; i++) {
			t[i - 1].tx_buf = &txb[i];
			t[i - 1].rx_buf = &rxb[i];
			t[i - 1].len = 1;
			t[i - 1].delay.value = 5;
			t[i - 1].delay.unit = SPI_DELAY_UNIT_USECS;
		}
		spi_message_init_with_transfers(&m, t, n - 1);
		ret = spi_sync_locked(c->spi, &m);
	} else {
		/* nothing more: a zero-length message ends the chip select */
		memset(t, 0, sizeof(c->t));
		spi_message_init_with_transfers(&m, t, 1);
		ret = spi_sync_locked(c->spi, &m);
	}
unlock:
	spi_bus_unlock(ctlr);
done:
	if (!ret && rx_len && atomic_read(&c->users))
		queue_frame(c, rxb, rx_len);
	if (!ret)
		ret = rx_len;
out:
	mutex_unlock(&c->xfer_lock);
	return ret;
}

/* gpio-ath79 runs its interrupts with handle_simple_irq, which does not mask a level interrupt
 * while the thread runs (IRQF_ONESHOT masks only with handle_level_irq): the line, high until
 * the frame is read, fired thousands of times per frame, each counted as unhandled, and the
 * kernel disabled interrupt 14 ("nobody cared") within a minute of boot. The interrupt is
 * masked here and unmasked once the thread has read the frame.
 *
 * On the remote (gpio-davinci, IRQ_TYPE_EDGE_RISING) no mask is needed: an edge while the thread
 * runs makes the thread run once more. The fix there is the drain loop in the thread: after one
 * frame dc can stay high with the next frame behind it and no new rising edge, and a thread that
 * read only one frame left that frame until the next write. Keep the loop on both boards. */
static irqreturn_t cc2544_irq(int irq, void *data)
{
	struct cc2544 *c = data;

	if (c->var->mask_irq_in_handler)
		disable_irq_nosync(irq);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t cc2544_irq_thread(int irq, void *data)
{
	struct cc2544 *c = data;
	int n, empty = 0, ret;

	for (n = 0; gpiod_get_value_cansleep(c->dc); n++) {
		if (n == DRAIN_MAX) {
			/* The level interrupt comes again once unmasked. An edge does not, with the line
			 * still high: a thread that stopped here left the frames of a fast transfer
			 * unread until the next write. The sleep lets the reader run. */
			if (c->var->mask_irq_in_handler)
				break;
			usleep_range(500, 1000);
			n = 0;
		}
		ret = cc2544_xfer(c, NULL, 0);
		if (ret < 0)
			break;
		/* a chip that hangs with the line high: the thread must end, disable_irq() and
		 * free_irq() (suspend, shutdown, remove) wait for it */
		empty = ret ? 0 : empty + 1;
		if (empty == DRAIN_MAX) {
			dev_warn_ratelimited(&c->spi->dev, "line high, %d reads without a frame\n", empty);
			break;
		}
	}
	if (c->var->mask_irq_in_handler)
		enable_irq(irq);
	return IRQ_HANDLED;
}

static struct cc2544 *to_cc(struct file *f)
{
	return container_of(f->private_data, struct cc2544, misc);
}

static int cc2544_open(struct inode *inode, struct file *f)
{
	atomic_inc(&to_cc(f)->users);
	return 0;
}

static int cc2544_release(struct inode *inode, struct file *f)
{
	atomic_dec(&to_cc(f)->users);
	return 0;
}

static ssize_t cc2544_write(struct file *f, const char __user *ubuf, size_t len, loff_t *off)
{
	struct cc2544 *c = to_cc(f);
	u8 buf[MAX_FRAME];
	int ret;

	if (len > MAX_FRAME)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	if (!c->var->whole_frame && len == MAX_FRAME && buf[0] == 0xb5 && buf[1] <= 6)
		return hub_large(c, buf);
	ret = cc2544_xfer(c, buf, len);
	return ret < 0 ? ret : 0;
}

static ssize_t cc2544_read(struct file *f, char __user *ubuf, size_t len, loff_t *off)
{
	struct cc2544 *c = to_cc(f);
	struct frame fr;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&c->q_lock, flags);
		if (c->q_head != c->q_tail) {
			fr = c->q[c->q_tail];
			c->q_tail = (c->q_tail + 1) % c->var->ring;
			spin_unlock_irqrestore(&c->q_lock, flags);
			break;
		}
		spin_unlock_irqrestore(&c->q_lock, flags);
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(c->rx_wait, READ_ONCE(c->q_head) != READ_ONCE(c->q_tail));
		if (ret)
			return ret;
	}
	if (len > fr.len)
		len = fr.len;
	if (copy_to_user(ubuf, fr.data, len))
		return -EFAULT;
	return len;
}

static const struct file_operations cc2544_fops = {
	.owner		= THIS_MODULE,
	.open		= cc2544_open,
	.release	= cc2544_release,
	.read		= cc2544_read,
	.write		= cc2544_write,
	.llseek		= noop_llseek,
};

static ssize_t reset_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct cc2544 *c = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(c->bad_0xff));
}

/* Pulse GPIO 15 (active low). NOTE: on Hub this line also resets the CSR8811 Bluetooth chip,
 * so userspace must stop hub_btstack and hciattach before writing "1" and attach the chip again
 * after it (#1146). */
static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct cc2544 *c = dev_get_drvdata(dev);
	unsigned long flags;
	bool do_reset = false;
	int ret;

	ret = kstrtobool(buf, &do_reset);
	if (ret)
		return ret;
	if (!do_reset)
		return count;

	/* the interrupt first: disable_irq() waits for the thread, and the thread takes xfer_lock */
	disable_irq(c->spi->irq);
	mutex_lock(&c->xfer_lock);
	gpiod_set_value_cansleep(c->reset, 1);
	msleep(50);
	gpiod_set_value_cansleep(c->reset, 0);
	msleep(100);
	c->hz = 0;			/* the next read sets the controller up again */
	spin_lock_irqsave(&c->q_lock, flags);
	c->q_head = c->q_tail = 0;
	spin_unlock_irqrestore(&c->q_lock, flags);
	WRITE_ONCE(c->bad_0xff, 0);
	mutex_unlock(&c->xfer_lock);
	enable_irq(c->spi->irq);

	dev_warn(dev, "CC2544/CSR8811 reset pulsed\n");
	return count;
}
static DEVICE_ATTR_RW(reset);

static int cc2544_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct resource *res;
	struct cc2544 *c;
	int ret;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->spi = spi;
	c->var = of_device_get_match_data(dev) ?: &hub_variant;
	c->q = devm_kcalloc(dev, c->var->ring, sizeof(*c->q), GFP_KERNEL);
	if (!c->q)
		return -ENOMEM;
	mutex_init(&c->xfer_lock);
	spin_lock_init(&c->q_lock);
	init_waitqueue_head(&c->rx_wait);

	c->ready = devm_gpiod_get(dev, "ready", GPIOD_IN);
	if (IS_ERR(c->ready))
		return dev_err_probe(dev, PTR_ERR(c->ready), "ready-gpios\n");
	/* out of reset now (the CSR8811 Bluetooth needs the line high as well) */
	c->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(c->reset))
		return dev_err_probe(dev, PTR_ERR(c->reset), "reset-gpios\n");
	/* the interrupt line: the threaded handler reads its level */
	c->dc = devm_gpiod_get(dev, "dc", GPIOD_ASIS);
	if (IS_ERR(c->dc))
		return dev_err_probe(dev, PTR_ERR(c->dc), "dc-gpios\n");
	spi->mode = c->var->mode;
	spi->bits_per_word = 8;
	spi->cs_setup.value = c->var->cs_setup_us;
	spi->cs_setup.unit = SPI_DELAY_UNIT_USECS;
	ret = spi_setup(spi);
	if (ret)
		return ret;
	res = platform_get_resource(to_platform_device(spi->controller->dev.parent), IORESOURCE_MEM, 0);
	c->regs = res ? devm_ioremap(dev, res->start, resource_size(res)) : NULL;
	c->large_at = jiffies - HZ;	/* 0 is in the future for the first 5 minutes */
	c->limit_at = jiffies;
	c->resume_until = jiffies - 1;
	if (!c->regs && c->var->whole_frame)
		return dev_err_probe(dev, -ENOMEM, "SPI registers\n");
	if (!spi->irq)
		return dev_err_probe(dev, -EINVAL, "no interrupt\n");
	ret = request_threaded_irq(spi->irq, cc2544_irq, cc2544_irq_thread, 0, "cc2544", c);
	if (ret)
		return ret;

	c->misc.minor = MISC_DYNAMIC_MINOR;
	c->misc.name = "rfspi";
	c->misc.fops = &cc2544_fops;
	c->misc.mode = 0600;
	ret = misc_register(&c->misc);
	if (ret)
		goto err_irq;
	spi_set_drvdata(spi, c);
	ret = device_create_file(dev, &dev_attr_reset);
	if (ret)
		dev_warn(dev, "could not create reset sysfs attr (%d)\n", ret);
	dev_info(dev, "/dev/rfspi ready (irq %d)\n", spi->irq);
	return 0;

err_irq:
	free_irq(spi->irq, c);
	return ret;
}

static void cc2544_remove(struct spi_device *spi)
{
	struct cc2544 *c = spi_get_drvdata(spi);

	device_remove_file(&spi->dev, &dev_attr_reset);
	misc_deregister(&c->misc);
	free_irq(spi->irq, c);
}

/*
 * Remote only, as the stock cc2544_spi_suspend / _shutdown: the CC2544 in reset (no line driven
 * high into it) while it has no power (harmony_juniper_pm takes RF enable, GPIO 60, low for the
 * sleep), its interrupt off. Stock also drove the interrupt and ready lines low; they are inputs
 * here (gpiolib refuses an output on a line in use as an interrupt), so nothing drives them.
 * Resume as cc2544_spi_resume: out of reset. Not on the Hub: its reset line also resets the
 * Bluetooth chip.
 */
static void cc2544_hold_reset(struct cc2544 *c)
{
	disable_irq(c->spi->irq);
	mutex_lock(&c->xfer_lock);	/* no transfer runs into the reset */
	c->hz = 0;			/* the controller may forget it in the sleep */
	gpiod_set_value_cansleep(c->reset, 1);
	mutex_unlock(&c->xfer_lock);
}

static int cc2544_suspend(struct device *dev)
{
	struct cc2544 *c = dev_get_drvdata(dev);

	if (c->var->reset_in_sleep)
		cc2544_hold_reset(c);
	return 0;
}

static int cc2544_resume(struct device *dev)
{
	struct cc2544 *c = dev_get_drvdata(dev);

	if (!c->var->reset_in_sleep)
		return 0;
	gpiod_set_value_cansleep(c->reset, 0);
	/* the CC2544 may pulse dc while SPI is still off (MISO high -> 0xff) */
	c->resume_until = jiffies + msecs_to_jiffies(500);
	enable_irq(c->spi->irq);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(cc2544_pm, cc2544_suspend, cc2544_resume);

static void cc2544_shutdown(struct spi_device *spi)
{
	struct cc2544 *c = spi_get_drvdata(spi);

	if (c && c->var->reset_in_sleep)
		cc2544_hold_reset(c);
}

static const struct of_device_id cc2544_of_match[] = {
	{ .compatible = "logitech,harmony-hub-cc2544", .data = &hub_variant },
	{ .compatible = "logitech,harmony-remote-cc2544", .data = &remote_variant },
	{}
};
MODULE_DEVICE_TABLE(of, cc2544_of_match);

static const struct spi_device_id cc2544_ids[] = {
	{ "harmony-hub-cc2544" },
	{ "harmony-remote-cc2544" },
	{}
};
MODULE_DEVICE_TABLE(spi, cc2544_ids);

static struct spi_driver cc2544_driver = {
	.probe		= cc2544_probe,
	.remove		= cc2544_remove,
	.shutdown	= cc2544_shutdown,
	.id_table	= cc2544_ids,
	.driver		= {
		.name = "harmony-cc2544",
		.of_match_table = cc2544_of_match,
		.pm = pm_sleep_ptr(&cc2544_pm),
	},
};
module_spi_driver(cc2544_driver);

MODULE_DESCRIPTION("Harmony Hub / remote CC2544 RF transceiver (/dev/rfspi, cc2544.ko interface)");
MODULE_LICENSE("GPL");
