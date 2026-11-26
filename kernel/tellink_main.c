// SPDX-License-Identifier: GPL-2.0
/*
 * tellink - IP over a serial telemetry link.
 *
 * A tty line discipline (N_DEVELOPMENT) that decodes TelLink frames from
 * raw serial bytes, plus a point-to-point net_device "tel%d" that gives the
 * decoded IP packets to the network stack. Reference design:
 * drivers/net/slip/slip.c (and drivers/net/can/slcan for alloc-on-open).
 *
 * Data paths:
 *   RX: UART irq -> tty flip buffer -> flush_to_ldisc (kworker)
 *       -> tl_receive_buf -> tl_frame decoder -> skb -> netif_rx -> IP stack
 *   TX: IP stack -> tl_xmit (softirq) -> tl_encode -> tty->ops->write
 *       tty has room again -> tl_write_wakeup (any ctx) -> tl_tx_work (process)
 *
 * Target kernel: 6.6+. Lines marked "API(6.6)" depend on the kernel version:
 * check them against /lib/modules/$(uname -r)/build/include before building.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/tty.h>
#include <linux/tty_ldisc.h>
#include <linux/netdevice.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/rcupdate.h>
#include <linux/u64_stats_sync.h>
#include <linux/debugfs.h>
#include <linux/sockios.h>
#include <linux/uaccess.h>
#include <linux/capability.h>

#include "tl_frame.h"

#define TL_MIN_MTU	68	/* smallest MTU IPv4 allows (RFC 791) */

static unsigned int mtu = 256;
module_param(mtu, uint, 0444);
MODULE_PARM_DESC(mtu, "Initial MTU of new tel interfaces (default 256)");

static unsigned int max_mtu = 1500;
module_param(max_mtu, uint, 0444);
MODULE_PARM_DESC(max_mtu, "Upper MTU bound; buffers are sized for it (default 1500)");

static struct dentry *tl_debugfs_root;

struct tl_rx_stats {
	struct u64_stats_sync syncp;
	u64_stats_t packets;
	u64_stats_t bytes;
	u64_stats_t dropped;		/* no memory / interface down */
	u64_stats_t crc_errors;
	u64_stats_t length_errors;	/* runt or oversize */
	u64_stats_t frame_errors;	/* bad escape/version/type, UART error */
};

struct tl_tx_stats {
	struct u64_stats_sync syncp;
	u64_stats_t packets;
	u64_stats_t bytes;
	u64_stats_t dropped;
	u64_stats_t errors;
};

/*
 * One instance per attached tty. Lives in netdev_priv(dev), so it is freed
 * by free_netdev() and must not be touched after that.
 */
struct tellink {
	struct net_device *dev;

	/*
	 * lock protects tty and every TX field below. It is shared by:
	 *   tl_xmit / tl_tx_timeout   softirq, BH already off -> spin_lock()
	 *   tl_tx_work / ndo_open/stop / tl_close  process    -> spin_lock_bh()
	 * The _bh variant is needed in process context: if a softirq ran
	 * tl_xmit on this CPU while we held the lock, it would spin forever.
	 * No hardirq path takes it (write_wakeup only schedules work), so
	 * spin_lock_irqsave is not needed.
	 */
	spinlock_t lock;
	struct tty_struct *tty;		/* NULL once detached */
	u8 *xbuff;			/* encoded frame being sent */
	size_t xbuff_size;
	u8 *xhead;			/* next byte to give the tty */
	size_t xleft;			/* bytes not yet accepted by the tty */
	bool tx_busy;			/* a frame is in xbuff, queue stopped */
	unsigned int tx_pending_bytes;	/* IP length of that frame, for stats */
	u8 tx_seq;
	struct work_struct tx_work;

	/*
	 * RX state. Only touched by tl_receive_buf, which the tty core
	 * serializes (one flush_to_ldisc work per port) and never runs
	 * concurrently with ldisc close. So no lock.
	 */
	struct tl_decoder dec;
	u8 *rbuff;
	bool rx_have_seq;
	u8 rx_next_seq;
	u32 rx_seq_gaps;		/* frames missing according to seq */
	u32 rx_bad_type;

	size_t max_payload;		/* == max_mtu at attach time */
	struct tl_rx_stats rxs;
	struct tl_tx_stats txs;
	struct dentry *dbg;
};

/* ------------------------------------------------------------- statistics */

/* Single writer: tl_receive_buf. */
static void tl_rx_inc(struct tellink *tl, u64_stats_t *ctr)
{
	u64_stats_update_begin(&tl->rxs.syncp);
	u64_stats_inc(ctr);
	u64_stats_update_end(&tl->rxs.syncp);
}

/* Writers serialized by tl->lock. */
static void tl_tx_inc(struct tellink *tl, u64_stats_t *ctr)
{
	u64_stats_update_begin(&tl->txs.syncp);
	u64_stats_inc(ctr);
	u64_stats_update_end(&tl->txs.syncp);
}

/*
 * Context: process (rtnl / sysfs readers), may race with both writers.
 * The fetch/retry loop gives a consistent 64-bit snapshot even on 32-bit
 * CPUs (Raspberry Pi), where a u64 cannot be read atomically.
 */
static void tl_get_stats64(struct net_device *dev,
			   struct rtnl_link_stats64 *s)
{
	struct tellink *tl = netdev_priv(dev);
	unsigned int start;
	u64 crc, len, frm;

	do {
		start = u64_stats_fetch_begin(&tl->rxs.syncp);
		s->rx_packets = u64_stats_read(&tl->rxs.packets);
		s->rx_bytes = u64_stats_read(&tl->rxs.bytes);
		s->rx_dropped = u64_stats_read(&tl->rxs.dropped);
		crc = u64_stats_read(&tl->rxs.crc_errors);
		len = u64_stats_read(&tl->rxs.length_errors);
		frm = u64_stats_read(&tl->rxs.frame_errors);
	} while (u64_stats_fetch_retry(&tl->rxs.syncp, start));
	s->rx_crc_errors = crc;
	s->rx_length_errors = len;
	s->rx_frame_errors = frm;
	s->rx_errors = crc + len + frm;

	do {
		start = u64_stats_fetch_begin(&tl->txs.syncp);
		s->tx_packets = u64_stats_read(&tl->txs.packets);
		s->tx_bytes = u64_stats_read(&tl->txs.bytes);
		s->tx_dropped = u64_stats_read(&tl->txs.dropped);
		s->tx_errors = u64_stats_read(&tl->txs.errors);
	} while (u64_stats_fetch_retry(&tl->txs.syncp, start));
}

/* --------------------------------------------------------------- TX path */

/*
 * The whole frame has been accepted by the tty driver. Count it and let
 * the stack send the next one.
 * Context: any; caller holds tl->lock and tl->tty != NULL.
 */
static void tl_tx_done(struct tellink *tl)
{
	u64_stats_update_begin(&tl->txs.syncp);
	u64_stats_inc(&tl->txs.packets);
	u64_stats_add(&tl->txs.bytes, tl->tx_pending_bytes);
	u64_stats_update_end(&tl->txs.syncp);

	tl->tx_busy = false;
	tl->xleft = 0;
	clear_bit(TTY_DO_WRITE_WAKEUP, &tl->tty->flags);
	netif_wake_queue(tl->dev);
}

/*
 * ndo_start_xmit.
 * Context: softirq (net_tx_action) or process with BH disabled
 * (dev_queue_xmit); TX queue lock held. Must not sleep.
 *
 * Flow control: one frame in flight. We stop the queue before writing;
 * it is woken when the tty has taken every byte (here at once, or later
 * from tl_tx_work). Without this, the stack would keep calling us while
 * xbuff still holds an unsent frame, and we would overwrite it.
 */
static netdev_tx_t tl_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct tellink *tl = netdev_priv(dev);
	size_t len;
	int actual;

	spin_lock(&tl->lock);

	if (!tl->tty || !netif_running(dev))
		goto drop;

	/*
	 * Packets queued before an MTU decrease can still be larger than the
	 * new MTU; xbuff is sized for max_mtu, so only that bound matters.
	 */
	if (skb->len > tl->max_payload)
		goto drop;

	if (WARN_ON_ONCE(tl->tx_busy)) {
		/* Queue should be stopped; ask the stack to retry later. */
		spin_unlock(&tl->lock);
		return NETDEV_TX_BUSY;
	}

	/*
	 * skb is linear: we don't advertise NETIF_F_SG, so the core
	 * linearizes fragmented skbs before calling us.
	 */
	len = tl_encode(tl->xbuff, tl->xbuff_size, TL_TYPE_DATA, tl->tx_seq,
			skb->data, skb->len);
	if (!len) {
		tl_tx_inc(tl, &tl->txs.errors);
		goto drop_nocount;
	}
	tl->tx_seq++;

	netif_stop_queue(dev);
	tl->tx_busy = true;
	tl->tx_pending_bytes = skb->len;

	/*
	 * Ask for write_wakeup BEFORE writing: the driver may drain its buffer
	 * and call write_wakeup before ->write even returns. If the bit were
	 * set afterwards, that wakeup would be lost and TX would stall.
	 */
	set_bit(TTY_DO_WRITE_WAKEUP, &tl->tty->flags);
	actual = tl->tty->ops->write(tl->tty, tl->xbuff, len);	/* API(6.6): returns ssize_t */
	if (actual < 0)
		actual = 0;
	tl->xhead = tl->xbuff + actual;
	tl->xleft = len - actual;

	/* Common case on a fast link: the driver took it all. Done now. */
	if (!tl->xleft)
		tl_tx_done(tl);

	spin_unlock(&tl->lock);
	dev_consume_skb_any(skb);
	return NETDEV_TX_OK;

drop:
	tl_tx_inc(tl, &tl->txs.dropped);
drop_nocount:
	spin_unlock(&tl->lock);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

/*
 * Push the rest of a partly written frame.
 * Context: process (system workqueue), may sleep, but we hold a spinlock
 * while touching the tty, so nothing below sleeps.
 */
static void tl_tx_work(struct work_struct *work)
{
	struct tellink *tl = container_of(work, struct tellink, tx_work);
	int actual;

	spin_lock_bh(&tl->lock);
	if (!tl->tty || !tl->tx_busy)
		goto out;	/* detached, or the frame was dropped */

	if (tl->xleft) {
		actual = tl->tty->ops->write(tl->tty, tl->xhead, tl->xleft);
		if (actual > 0) {
			tl->xhead += actual;
			tl->xleft -= actual;
		}
	}
	if (!tl->xleft)
		tl_tx_done(tl);
out:
	spin_unlock_bh(&tl->lock);
}

/*
 * The tty driver has room again.
 * Context: ANY, including hardirq (UART TX-empty interrupt) and from
 * inside our own tty->ops->write call (while we hold tl->lock). So we must
 * not take tl->lock here (that would deadlock in the second case) and must
 * not sleep: just schedule the work item.
 *
 * disc_data is read under RCU because write_wakeup can race with
 * close/hangup clearing it (same fix as slip.c, commit 0ace17d56824).
 */
static void tl_write_wakeup(struct tty_struct *tty)
{
	struct tellink *tl;

	rcu_read_lock();
	tl = rcu_dereference(tty->disc_data);
	if (tl)
		schedule_work(&tl->tx_work);
	rcu_read_unlock();
}

/*
 * ndo_tx_timeout: the queue has been stopped for watchdog_timeo, so the tty
 * is not draining (flow control stuck, cable pulled, radio gone).
 * Drop the stuck frame so the interface can recover.
 * Context: softirq (dev_watchdog timer), TX queue lock held.
 */
static void tl_tx_timeout(struct net_device *dev, unsigned int txqueue)
{
	struct tellink *tl = netdev_priv(dev);

	spin_lock(&tl->lock);
	if (tl->tx_busy) {
		netdev_warn(dev, "transmit timed out, %zu bytes stuck in tty\n",
			    tl->xleft);
		tl_tx_inc(tl, &tl->txs.errors);
		tl->tx_busy = false;
		tl->xleft = 0;
		if (tl->tty)
			clear_bit(TTY_DO_WRITE_WAKEUP, &tl->tty->flags);
	}
	netif_wake_queue(dev);
	spin_unlock(&tl->lock);
}

/* ------------------------------------------------------------- netdev ops */

/* Context: process, rtnl held ("ip link set tel0 up"). May sleep. */
static int tl_dev_open(struct net_device *dev)
{
	struct tellink *tl = netdev_priv(dev);

	spin_lock_bh(&tl->lock);
	if (!tl->tty) {
		spin_unlock_bh(&tl->lock);
		return -ENODEV;
	}
	tl->tx_busy = false;
	tl->xleft = 0;
	spin_unlock_bh(&tl->lock);

	netif_start_queue(dev);
	return 0;
}

/* Context: process, rtnl held ("ip link set down" or unregister). May sleep. */
static int tl_dev_stop(struct net_device *dev)
{
	struct tellink *tl = netdev_priv(dev);

	spin_lock_bh(&tl->lock);
	if (tl->tty)
		clear_bit(TTY_DO_WRITE_WAKEUP, &tl->tty->flags);
	netif_stop_queue(dev);
	/* Forget a half-sent frame; the peer's CRC rejects the fragment. */
	tl->tx_busy = false;
	tl->xleft = 0;
	spin_unlock_bh(&tl->lock);
	return 0;
}

static const struct net_device_ops tl_netdev_ops = {
	.ndo_open	= tl_dev_open,
	.ndo_stop	= tl_dev_stop,
	.ndo_start_xmit	= tl_xmit,
	.ndo_get_stats64 = tl_get_stats64,
	.ndo_tx_timeout	= tl_tx_timeout,	/* API(6.6): (dev, txqueue) since 5.6 */
	/*
	 * No ndo_change_mtu: the core already checks min_mtu..max_mtu, and our
	 * buffers are sized for max_mtu, so an MTU change needs no realloc.
	 */
};

/* alloc_netdev() setup callback. Context: process, may sleep. */
static void tl_setup(struct net_device *dev)
{
	dev->netdev_ops = &tl_netdev_ops;

	/* Raw IP, no link-layer header or address (like tun in L3 mode). */
	dev->type = ARPHRD_NONE;
	dev->hard_header_len = 0;
	dev->addr_len = 0;
	dev->flags = IFF_POINTOPOINT | IFF_NOARP;

	dev->mtu = mtu;
	dev->min_mtu = TL_MIN_MTU;
	dev->max_mtu = max_mtu;

	/* Short queue: at 57600 baud each 256-byte frame takes ~45 ms. */
	dev->tx_queue_len = 16;
	dev->watchdog_timeo = 20 * HZ;
}

/* --------------------------------------------------------------- RX path */

static const char *tl_event_name(enum tl_event ev)
{
	switch (ev) {
	case TL_EV_CRC:		return "crc";
	case TL_EV_OVERSIZE:	return "oversize";
	case TL_EV_RUNT:	return "runt";
	case TL_EV_BAD_ESC:	return "bad escape";
	case TL_EV_BAD_VERSION:	return "bad version";
	default:		return "?";
	}
}

/* Context: process (kworker running flush_to_ldisc). */
static void tl_rx_bad(struct tellink *tl, enum tl_event ev)
{
	switch (ev) {
	case TL_EV_CRC:
		tl_rx_inc(tl, &tl->rxs.crc_errors);
		break;
	case TL_EV_OVERSIZE:
	case TL_EV_RUNT:
		tl_rx_inc(tl, &tl->rxs.length_errors);
		break;
	default:
		tl_rx_inc(tl, &tl->rxs.frame_errors);
		break;
	}
	if (net_ratelimit())
		netdev_dbg(tl->dev, "rx frame dropped: %s\n", tl_event_name(ev));
}

/*
 * Count frames lost on the link from sequence numbers. A peer re-attach
 * restarts seq at 0 and shows up as one gap; that is acceptable.
 */
static void tl_rx_track_seq(struct tellink *tl, u8 seq)
{
	if (tl->rx_have_seq && seq != tl->rx_next_seq)
		tl->rx_seq_gaps += (u8)(seq - tl->rx_next_seq);
	tl->rx_next_seq = seq + 1;
	tl->rx_have_seq = true;
}

/*
 * A valid frame: wrap its payload in an skb and give it to the stack.
 * Context: process (kworker). netif_rx() may be called from any context
 * since 5.18 (it disables BH itself when needed).
 */
static void tl_rx_frame(struct tellink *tl, const struct tl_packet *pkt)
{
	struct net_device *dev = tl->dev;
	struct sk_buff *skb;
	__be16 proto;

	tl_rx_track_seq(tl, pkt->seq);

	if (pkt->type != TL_TYPE_DATA || pkt->len == 0)
		goto bad_frame;

	/* No L2 header: the IP version nibble tells us the protocol. */
	switch (pkt->payload[0] >> 4) {
	case 4:
		proto = htons(ETH_P_IP);
		break;
	case 6:
		proto = htons(ETH_P_IPV6);
		break;
	default:
		goto bad_frame;
	}

	if (!netif_running(dev)) {
		tl_rx_inc(tl, &tl->rxs.dropped);
		return;
	}

	/*
	 * netdev_alloc_skb: GFP_ATOMIC, sets skb->dev, reserves NET_SKB_PAD
	 * headroom. No NET_IP_ALIGN needed: there is no 14-byte Ethernet
	 * header in front, so the IP header is already aligned.
	 */
	skb = netdev_alloc_skb(dev, pkt->len);
	if (!skb) {
		tl_rx_inc(tl, &tl->rxs.dropped);
		return;
	}
	skb_put_data(skb, pkt->payload, pkt->len);
	skb->protocol = proto;
	skb_reset_mac_header(skb);
	skb_reset_network_header(skb);

	/* Count before netif_rx: after it, the skb belongs to the stack. */
	u64_stats_update_begin(&tl->rxs.syncp);
	u64_stats_inc(&tl->rxs.packets);
	u64_stats_add(&tl->rxs.bytes, pkt->len);
	u64_stats_update_end(&tl->rxs.syncp);

	netif_rx(skb);
	return;

bad_frame:
	tl->rx_bad_type++;
	tl_rx_inc(tl, &tl->rxs.frame_errors);
}

/*
 * Bytes from the tty driver.
 * Context: process (flush_to_ldisc work item). Serialized per tty, never
 * concurrent with ldisc open/close. Technically may sleep, but it should
 * not: it holds up every later byte on this port.
 * @fp: per-byte flags (TTY_NORMAL, TTY_PARITY, TTY_FRAME, ...) or NULL.
 */
static void tl_receive_buf(struct tty_struct *tty, const u8 *cp,
			   const u8 *fp, size_t count)	/* API(6.6) */
{
	struct tellink *tl = tty->disc_data;
	struct tl_packet pkt;
	enum tl_event ev;

	if (!tl)
		return;

	while (count--) {
		if (fp && *fp++ != TTY_NORMAL) {
			/* UART flagged this byte: the current frame is junk. */
			tl_decoder_line_error(&tl->dec);
			tl_rx_inc(tl, &tl->rxs.frame_errors);
			cp++;
			continue;
		}

		ev = tl_decode_byte(&tl->dec, *cp++, &pkt);
		if (ev == TL_EV_NONE)
			continue;
		if (ev == TL_EV_FRAME)
			tl_rx_frame(tl, &pkt);
		else
			tl_rx_bad(tl, ev);
	}
}

/* --------------------------------------------------------------- debugfs */

/*
 * /sys/kernel/debug/tellink/<tty>/ : decoder detail counters.
 * Named after the tty (unique), not the netdev (may clash across netns).
 * debugfs errors are deliberately ignored (kernel convention).
 */
static void tl_debugfs_init(struct tellink *tl, struct tty_struct *tty)
{
	struct dentry *d = debugfs_create_dir(tty->name, tl_debugfs_root);
	struct tl_dec_stats *s = &tl->dec.stats;

	tl->dbg = d;
	debugfs_create_u32("rx_frames", 0444, d, &s->frames);
	debugfs_create_u32("crc_errors", 0444, d, &s->crc_errors);
	debugfs_create_u32("oversize", 0444, d, &s->oversize);
	debugfs_create_u32("runts", 0444, d, &s->runts);
	debugfs_create_u32("bad_escapes", 0444, d, &s->bad_escapes);
	debugfs_create_u32("bad_versions", 0444, d, &s->bad_versions);
	debugfs_create_u32("line_errors", 0444, d, &s->line_errors);
	debugfs_create_u32("rx_seq_gaps", 0444, d, &tl->rx_seq_gaps);
	debugfs_create_u32("rx_bad_type", 0444, d, &tl->rx_bad_type);
}

/* ------------------------------------------------------------ ldisc ops */

/*
 * TIOCSETD(N_DEVELOPMENT) on a tty.
 * Context: process, tty lock held, may sleep (GFP_KERNEL, register_netdev
 * which takes rtnl).
 */
static int tl_open(struct tty_struct *tty)
{
	struct net_device *dev;
	struct tellink *tl;
	int err;

	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (!tty->ops->write)
		return -EOPNOTSUPP;

	dev = alloc_netdev(sizeof(*tl), "tel%d", NET_NAME_ENUM, tl_setup);
	if (!dev)
		return -ENOMEM;

	tl = netdev_priv(dev);
	tl->dev = dev;
	tl->tty = tty;
	tl->max_payload = max_mtu;
	spin_lock_init(&tl->lock);
	INIT_WORK(&tl->tx_work, tl_tx_work);
	u64_stats_init(&tl->rxs.syncp);
	u64_stats_init(&tl->txs.syncp);

	tl->xbuff_size = TL_ENCODED_MAX(max_mtu);
	tl->xbuff = kmalloc(tl->xbuff_size, GFP_KERNEL);
	tl->rbuff = kmalloc(TL_DECODE_BUF(max_mtu), GFP_KERNEL);
	if (!tl->xbuff || !tl->rbuff) {
		err = -ENOMEM;
		goto err_free;
	}
	tl_decoder_init(&tl->dec, tl->rbuff, TL_DECODE_BUF(max_mtu));

	err = register_netdev(dev);
	if (err)
		goto err_free;

	/* From here on write_wakeup / receive_buf can find us. */
	rcu_assign_pointer(tty->disc_data, tl);
	tl_debugfs_init(tl, tty);

	netdev_info(dev, "attached to %s (mtu %u, max_mtu %u)\n",
		    tty->name, mtu, max_mtu);
	return 0;

err_free:
	kfree(tl->rbuff);	/* kfree(NULL) is a no-op */
	kfree(tl->xbuff);
	free_netdev(dev);	/* also frees tl */
	return err;
}

/*
 * Detach: TIOCSETD to another ldisc, last close of the tty, or hangup.
 * Context: process, may sleep. Can be called twice (hangup, then the
 * ldisc switch that follows), so it must be idempotent.
 *
 * Teardown order matters; each step closes one way in:
 *   1. disc_data = NULL + synchronize_rcu: write_wakeup can no longer
 *      find us, so nobody new can schedule tx_work.
 *   2. unregister_netdev: ndo_stop runs, the stack stops calling xmit,
 *      and it waits until in-flight xmit calls and skb refs are gone.
 *   3. tty = NULL under lock: a tx_work that is still queued sees it and
 *      does nothing.
 *   4. cancel_work_sync: wait for a running tx_work to finish.
 *   5. Free buffers, then free_netdev (frees tl itself) last.
 */
static void tl_close(struct tty_struct *tty)
{
	struct tellink *tl = tty->disc_data;

	if (!tl)
		return;

	rcu_assign_pointer(tty->disc_data, NULL);
	synchronize_rcu();

	debugfs_remove_recursive(tl->dbg);
	unregister_netdev(tl->dev);

	spin_lock_bh(&tl->lock);
	tl->tty = NULL;
	spin_unlock_bh(&tl->lock);

	cancel_work_sync(&tl->tx_work);
	clear_bit(TTY_DO_WRITE_WAKEUP, &tty->flags);

	pr_info("tellink: detached from %s\n", tty->name);

	kfree(tl->rbuff);
	kfree(tl->xbuff);
	free_netdev(tl->dev);
}

/*
 * Carrier lost / tty hung up (e.g. USB-UART unplugged).
 * Context: process, may sleep. API(6.6): returns void since 5.14.
 */
static void tl_hangup(struct tty_struct *tty)
{
	tl_close(tty);
}

/*
 * ioctl on the tty fd. SIOCGIFNAME lets tellinkattach print "tel0".
 * Context: process, may sleep. ldisc ref held, so close can't run.
 */
static int tl_ioctl(struct tty_struct *tty, unsigned int cmd,
		    unsigned long arg)	/* API(6.6): no struct file * since 5.17 */
{
	struct tellink *tl = tty->disc_data;

	switch (cmd) {
	case SIOCGIFNAME:
		if (!tl)
			return -ENODEV;
		if (copy_to_user((void __user *)arg, tl->dev->name,
				 strlen(tl->dev->name) + 1))
			return -EFAULT;
		return 0;
	default:
		/* Let termios ioctls (TCGETS, ...) still work. */
		return tty_mode_ioctl(tty, cmd, arg);	/* API(6.6) */
	}
}

static struct tty_ldisc_ops tl_ldisc = {
	.owner		= THIS_MODULE,	/* pins the module while attached */
	.num		= N_DEVELOPMENT,
	.name		= "tellink",
	.open		= tl_open,
	.close		= tl_close,
	.hangup		= tl_hangup,
	.ioctl		= tl_ioctl,
	.receive_buf	= tl_receive_buf,
	.write_wakeup	= tl_write_wakeup,
};

/* ----------------------------------------------------------- module init */

static int __init tl_init(void)
{
	int err;

	if (max_mtu < TL_MIN_MTU || max_mtu > TL_MAX_PAYLOAD) {
		pr_err("tellink: max_mtu must be %d..%d\n",
		       TL_MIN_MTU, TL_MAX_PAYLOAD);
		return -EINVAL;
	}
	if (mtu < TL_MIN_MTU || mtu > max_mtu) {
		pr_err("tellink: mtu must be %d..max_mtu\n", TL_MIN_MTU);
		return -EINVAL;
	}

	tl_debugfs_root = debugfs_create_dir("tellink", NULL);

	err = tty_register_ldisc(&tl_ldisc);	/* API(6.6): takes ops (5.14+) */
	if (err) {
		pr_err("tellink: can't register ldisc %d: %d\n",
		       N_DEVELOPMENT, err);
		debugfs_remove_recursive(tl_debugfs_root);
		return err;
	}
	pr_info("tellink: line discipline %d registered\n", N_DEVELOPMENT);
	return 0;
}

/*
 * rmmod while attached is refused by the module refcount (.owner above),
 * so when we get here no tty uses the ldisc and every tx_work is cancelled.
 */
static void __exit tl_exit(void)
{
	tty_unregister_ldisc(&tl_ldisc);
	debugfs_remove_recursive(tl_debugfs_root);
}

module_init(tl_init);
module_exit(tl_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TelLink: IP over serial telemetry link (line discipline + netdev)");
MODULE_ALIAS_LDISC(N_DEVELOPMENT);
