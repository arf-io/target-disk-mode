// SPDX-License-Identifier: GPL-2.0 OR MIT
#include <linux/blk-mq.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/dmapool.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/scatterlist.h>
#include <linux/thunderbolt.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <scsi/scsi_common.h>
#include <scsi/scsi_proto.h>

static bool writable;
module_param(writable, bool, 0444);
MODULE_PARM_DESC(writable, "Allow writes to attached disks");

static bool recover;
module_param(recover, bool, 0444);
MODULE_PARM_DESC(recover, "Attempt automatic recovery after an I/O fault");

static bool duplex;
module_param(duplex, bool, 0444);
MODULE_PARM_DESC(duplex, "Allow one unacknowledged command in each data direction");

#define TDM_DATA_RING_FRAMES 2048
#define TDM_DEFAULT_TRANSFER_KIB 8192
#define TDM_MAX_DATA_IRQ_US 128
#define TDM_DEFAULT_DATA_IRQ_US 32
#define TDM_QUEUE_DEPTH 8
#define TDM_TIMEOUT (10 * HZ)
#define TDM_CONTROL_RETRIES 5
#define TDM_CONTROL_RETRY_MS 5000
#define TDM_CAP_NO_E2E BIT(0)
#define TDM_CAP_FRAME_4K BIT(1)
#define TDM_INITIATOR_CAPS (TDM_CAP_NO_E2E | TDM_CAP_FRAME_4K)
#define TDM_FRAME_2K 2048

static unsigned int max_transfer_kib = TDM_DEFAULT_TRANSFER_KIB;
module_param(max_transfer_kib, uint, 0444);
MODULE_PARM_DESC(max_transfer_kib, "Maximum KiB per SCSI command (4-8192)");

static unsigned int data_irq_us = TDM_DEFAULT_DATA_IRQ_US;
module_param(data_irq_us, uint, 0444);
MODULE_PARM_DESC(data_irq_us, "Data ring interrupt moderation interval in us (0-128)");

enum tdm_op {
	TDM_LOGIN = 0, TDM_LOGIN_REPLY = 1, TDM_LOGOUT = 2, TDM_RESET = 3,
	TDM_STATUS = 4,
	TDM_ALLOCATE = 5, TDM_CONFIRM = 6, TDM_NEW_LOGIN = 10,
	TDM_MGMT_ACK = 9, TDM_NEW_LOGIN_REPLY = 11,
};

struct tdm_control {
	u32 route_hi, route_lo, length;
	uuid_t protocol, initiator, target;
	u32 op, id;
	u32 args[7];
};

static const uuid_t utdm_uuid = UUID_INIT(0xf046c552, 0x45bc, 0xdf11,
		0x85, 0x1a, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66);

static int exchange(struct tb_service *svc, u32 id, u32 op, u32 hop,
		    struct tdm_control *reply)
{
	struct tb_xdomain *xd = tb_service_parent(svc);
	struct tdm_control req = {
		.route_hi = upper_32_bits(xd->route), .route_lo = lower_32_bits(xd->route),
		.protocol = utdm_uuid, .initiator = *xd->local_uuid, .target = *xd->remote_uuid,
		.op = op, .id = id,
	};
	size_t bytes = offsetof(struct tdm_control, args);
	unsigned int words;
	int ret;

	if (op == TDM_NEW_LOGIN) {
		req.args[1] = hop;
		req.args[2] = TDM_INITIATOR_CAPS;
		bytes = sizeof(req);
	} else if (op == TDM_LOGIN) {
		req.args[1] = hop;
		bytes += 2 * sizeof(u32);
	} else if (op == TDM_ALLOCATE) {
		req.args[2] = hop;
		bytes += 3 * sizeof(u32);
	}
	req.length = bytes / 4 - 3;
	memset(reply, 0, sizeof(*reply));
	ret = tb_xdomain_request(xd, &req, bytes, TB_CFG_PKG_XDOMAIN_REQ, reply,
				 sizeof(*reply), TB_CFG_PKG_XDOMAIN_RESP, 3000);
	if (ret) {
		dev_err(&svc->dev, "control %u failed: %d\n", op, ret);
		return ret;
	}
	dev_info(&svc->dev, "control %u -> %u, id %u, length %#x, args %u %u %u\n",
		 op, reply->op, reply->id, reply->length, reply->args[0], reply->args[1],
		 reply->args[2]);
	words = reply->length & 0x3f;
	if (!uuid_equal(&reply->protocol, &utdm_uuid) ||
	    !uuid_equal(&reply->initiator, &req.initiator) ||
	    !uuid_equal(&reply->target, &req.target) ||
	    words > sizeof(*reply) / sizeof(u32) - 3)
		return -EPROTO;
	if (reply->id != id)
		return -EAGAIN;
	switch (reply->op) {
	case TDM_MGMT_ACK:
		return words >= 14 ? 0 : -EPROTO;
	case TDM_STATUS:
		return words >= 15 ? 0 : -EPROTO;
	case TDM_LOGIN_REPLY:
		return words >= 16 ? 0 : -EPROTO;
	case TDM_NEW_LOGIN_REPLY:
	case TDM_CONFIRM:
		return words >= 17 ? 0 : -EPROTO;
	default:
		return -EPROTO;
	}
}

enum channel_id { COMMAND, RESPONSE, DATA_OUT, DATA_IN, CHANNELS };

struct channel;
struct tdm_io;
struct session;

struct tdm_frame {
	struct ring_frame frame;
	struct channel *channel;
	struct tdm_io *io;
	void *buf;
	dma_addr_t coherent_dma;
	size_t mapping_size;
	bool direct;
};

struct channel {
	struct tb_ring *ring;
	struct dma_pool *pool;
	struct session *session;
	struct tdm_frame *frames;
	unsigned int depth;
	unsigned int active_frames; /* Data descriptors reserved until completion. */
	struct completion done;
	int hop;
	bool canceled, started;
};

struct session {
	struct tb_service *svc;
	struct channel chan[CHANNELS];
	bool login, e2e, routed[2];
	spinlock_t lock;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct work_struct reconnect;
	struct list_head pending, ready, active;
	struct tdm_io *by_tag[TDM_QUEUE_DEPTH];
	bool failed, flush_active, reset_required, online, recovering;
	bool suspended, removing;
	unsigned int frame_size;
	unsigned int max_frames;
	unsigned int transfer_kib;
	u32 next_control_id;
	u32 block_size;
	u64 sectors;
	struct scatterlist *sg;
	struct blk_mq_tag_set tags;
	struct gendisk *disk;
};

enum tdm_io_event {
	TDM_COMMAND_DONE = BIT(0),
	TDM_DATA_DONE = BIT(1),
	TDM_STATUS_DONE = BIT(2),
};

struct tdm_io {
	struct list_head node;
	struct request *rq;
	struct scatterlist *sg;
	unsigned int sg_nents;
	u32 tag;
	unsigned int frames;
	u8 done;
	blk_status_t status;
	enum channel_id dir;
	bool bounce;
};

struct wire_cmd {
	uuid_t protocol;
	__le32 type, tag, lun, length_hi, length_lo, reserved, hop;
	u8 cdb[16];
};

static_assert(sizeof(struct wire_cmd) == 60);

struct wire_status {
	uuid_t protocol;
	__le32 type, tag, lun, result;
	u8 status, reserved;
	__le16 sense_length;
	u8 sense[];
};

static_assert(sizeof(struct wire_status) == 36);

static bool valid_status(const struct wire_status *status, size_t size)
{
	return size >= sizeof(*status) &&
	       uuid_equal(&status->protocol, &utdm_uuid) &&
	       le32_to_cpu(status->type) == 1 && !status->lun &&
	       le16_to_cpu(status->sense_length) <= size - sizeof(*status);
}

static blk_status_t scsi_error(struct session *s, const struct wire_status *status)
{
	if (IS_REACHABLE(CONFIG_SCSI) && status->status == SAM_STAT_CHECK_CONDITION) {
		struct scsi_sense_hdr sense;

		if (scsi_normalize_sense(status->sense, le16_to_cpu(status->sense_length),
					 &sense)) {
			dev_dbg(&s->svc->dev, "SCSI tag %u sense %02x/%02x/%02x\n",
				le32_to_cpu(status->tag), sense.sense_key, sense.asc, sense.ascq);
			switch (sense.sense_key) {
			case MEDIUM_ERROR:
				return BLK_STS_MEDIUM;
			case DATA_PROTECT:
				return BLK_STS_PROTECTION;
			case VOLUME_OVERFLOW:
				return BLK_STS_NOSPC;
			}
		}
	}

	return BLK_STS_IOERR;
}

static void frame_done(struct tb_ring *ring, struct ring_frame *frame, bool canceled)
{
	struct channel *c = container_of(frame, struct tdm_frame, frame)->channel;
	c->canceled = canceled;
	complete(&c->done);
}

static int alloc_frame_buffer(struct tdm_frame *slot, gfp_t gfp)
{
	if (slot->buf)
		return 0;

	slot->buf = dma_pool_alloc(slot->channel->pool, gfp, &slot->coherent_dma);
	if (!slot->buf)
		return -ENOMEM;
	slot->frame.buffer_phy = slot->coherent_dma;
	return 0;
}

static void free_frame_buffer(struct tdm_frame *slot)
{
	if (!slot->buf)
		return;

	dma_pool_free(slot->channel->pool, slot->buf, slot->coherent_dma);
	slot->buf = NULL;
	slot->coherent_dma = 0;
}

static int open_channel(struct session *s, int i, int hop)
{
	struct channel *c = &s->chan[i];
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	bool tx = i == COMMAND || i == DATA_OUT;
	bool data = i >= DATA_OUT;
	unsigned int flags = RING_FLAG_FRAME;
	unsigned int ring_size = data ? TDM_DATA_RING_FRAMES + 1 : TDM_QUEUE_DEPTH + 1;
	unsigned int n;
	int ret;

	if (c->hop < 0) {
		c->hop = tx ? tb_xdomain_alloc_out_hopid(xd, hop) :
			      tb_xdomain_alloc_in_hopid(xd, hop);
		if (c->hop < 0)
			return c->hop;
	}
	if (hop >= 0 && c->hop != hop)
		return -EBUSY;
	c->session = s;
	c->depth = TDM_QUEUE_DEPTH * (data ? s->max_frames : 1);
	c->frames = kvcalloc(c->depth, sizeof(*c->frames), GFP_KERNEL);
	if (!c->frames)
		return -ENOMEM;
	if (s->e2e)
		flags |= RING_FLAG_E2E;
	c->ring = tx ? tb_ring_alloc_tx(xd->tb->nhi, -1, ring_size, flags) :
		tb_ring_alloc_rx(xd->tb->nhi, -1, ring_size,
				 flags, s->e2e ? s->chan[i - 1].ring->hop : 0,
				 BIT(1), BIT(2), NULL, NULL);
	if (!c->ring)
		return -ENOMEM;
	if (data && data_irq_us) {
		ret = tb_ring_throttling(c->ring, data_irq_us * NSEC_PER_USEC);
		if (ret)
			return ret;
	}
	c->pool = dma_pool_create("targetdm-frame", tb_ring_dma_device(c->ring),
				  TB_MAX_FRAME_SIZE, TB_MAX_FRAME_SIZE, 0);
	if (!c->pool)
		return -ENOMEM;
	init_completion(&c->done);
	for (n = 0; n < c->depth; n++)
		c->frames[n].channel = c;
	/* The synchronous capacity probe uses the first data slot. */
	for (n = 0; n < (data ? 1 : c->depth); n++) {
		ret = alloc_frame_buffer(&c->frames[n], GFP_KERNEL);
		if (ret)
			return ret;
	}
	tb_ring_start(c->ring);
	c->started = true;
	return 0;
}

/*
 * The ring completes descriptors in order. Only the final descriptor needs
 * to wake the caller. All of the preceding RX descriptors are then available
 * for length and error checks.
 */
static int enqueue_frame(struct tb_ring *ring, struct ring_frame *frame, bool more)
{
#ifdef TDM_HAS_RING_BATCHING
	if (more)
		return ring->is_tx ? tb_ring_tx_more(ring, frame) : tb_ring_rx_more(ring, frame);
#endif
	return ring->is_tx ? tb_ring_tx(ring, frame) : tb_ring_rx(ring, frame);
}

static int enqueue(struct channel *c, struct tdm_frame *slots, size_t bytes,
		   unsigned int count, ring_cb callback)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		struct ring_frame *frame = &slots[i].frame;
		size_t length = min_t(size_t, bytes, c->session->frame_size);
		int ret;

		frame->callback = i == count - 1 ? callback : NULL;
		frame->flags = 0;
		frame->size = length % TB_MAX_FRAME_SIZE;
		frame->sof = 1;
		frame->eof = 2;
		ret = enqueue_frame(c->ring, frame, i + 1 < count);
		if (ret)
			return ret;
		bytes -= length;
	}
	return 0;
}

static int post(struct channel *c, size_t bytes, unsigned int count)
{
	reinit_completion(&c->done);
	c->canceled = false;
	return enqueue(c, c->frames, bytes, count, frame_done);
}

static int check_frames(struct session *s, enum channel_id id,
			struct tdm_frame *slots, unsigned int count, size_t bytes)
{
	unsigned int n;

	for (n = 0; n < count; n++) {
		const struct ring_frame *frame = &slots[n].frame;
		size_t length = min_t(size_t, bytes, s->frame_size);

		if (frame->flags & (RING_DESC_CRC_ERROR | RING_DESC_BUFFER_OVERRUN) ||
		    frame->eof != 2 || (length && tb_ring_frame_size(frame) != length)) {
			dev_err(&s->svc->dev,
				"channel %d frame %u flags %x sof %u eof %u size %u expected %zu\n",
				id, n, frame->flags, frame->sof, frame->eof, frame->size, length);
			return -EIO;
		}
		bytes -= length;
	}
	return 0;
}

static int wait_frames(struct session *s, int i, unsigned int count, size_t bytes)
{
	struct channel *c = &s->chan[i];

	if (!wait_for_completion_timeout(&c->done, TDM_TIMEOUT)) {
		dev_err(&s->svc->dev, "timeout on channel %d\n", i);
		return -ETIMEDOUT;
	}
	if (c->canceled)
		return -EIO;
	return c->ring->is_tx ? 0 : check_frames(s, i, c->frames, count, bytes);
}

static int route(struct session *s, int pair, bool enable)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	struct channel *tx = &s->chan[pair * 2], *rx = tx + 1;
	int ret;

	if (enable)
		ret = tb_xdomain_enable_paths(xd, tx->hop, tx->ring->hop, rx->hop, rx->ring->hop);
	else
		ret = tb_xdomain_disable_paths(xd, tx->hop, tx->ring->hop, rx->hop, rx->ring->hop);
	if (!ret)
		s->routed[pair] = enable;
	return ret;
}

static void stop_rings(struct session *s)
{
	int i;

	for (i = 0; i < CHANNELS; i++) {
		struct channel *c = &s->chan[i];

		if (c->started) {
			tb_ring_stop(c->ring);
			c->started = false;
		}
	}
}

static int control(struct session *s, enum tdm_op op, u32 hop, struct tdm_control *reply)
{
	return exchange(s->svc, s->next_control_id++, op, hop, reply);
}

static int management_reset(struct session *s)
{
	struct tdm_control reply;
	int ret;

	ret = control(s, TDM_RESET, 0, &reply);
	if (ret)
		return ret;
	if (reply.op != TDM_MGMT_ACK && (reply.op != TDM_STATUS || reply.args[0]))
		return -EPROTO;
	return 0;
}

static int setup_control(struct session *s, enum tdm_op op, u32 hop,
			 struct tdm_control *reply)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	bool allocate = op == TDM_ALLOCATE;
	unsigned int retries;
	int ret;

	for (retries = 0; ; retries++) {
		if (READ_ONCE(xd->is_unplugged) || READ_ONCE(s->removing))
			return -ENODEV;
		ret = control(s, op, hop, reply);
		if (!ret && reply->op != TDM_STATUS &&
		    (allocate ? reply->op != TDM_CONFIRM :
		     reply->op != TDM_NEW_LOGIN_REPLY && reply->op != TDM_LOGIN_REPLY))
			return -EPROTO;
		if (!ret && (reply->op == TDM_STATUS || reply->args[0])) {
			/* The recovery kext considers these login statuses retryable. */
			if (!allocate && reply->args[0] != U32_MAX &&
			    reply->args[0] != 4 && reply->args[0] != 7)
				return -EIO;
			ret = -EAGAIN;
		}
		if ((ret != -EAGAIN && ret != -ETIMEDOUT) || retries == TDM_CONTROL_RETRIES)
			return ret;
		if (READ_ONCE(xd->is_unplugged) || READ_ONCE(s->removing))
			return -ENODEV;

		/* The recovery kext retries login with the original packet format. */
		if (op == TDM_NEW_LOGIN)
			op = TDM_LOGIN;
		msleep(TDM_CONTROL_RETRY_MS);
	}
}

static void close_session(struct session *s)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	struct tdm_control reply;
	int i;

	if (s->login && !xd->is_unplugged) {
		int ret;

		if (s->reset_required) {
			ret = management_reset(s);
			if (ret)
				dev_warn(&s->svc->dev, "management reset failed: %d\n", ret);
		}
		ret = control(s, TDM_LOGOUT, 0, &reply);
		if (!ret && (reply.op != TDM_STATUS || reply.args[0]))
			dev_warn(&s->svc->dev, "target rejected logout\n");
	}
	s->login = false;
	s->reset_required = false;
	for (i = 1; i >= 0; i--) {
		if (s->routed[i]) {
			route(s, i, false);
			s->routed[i] = false;
		}
	}
	stop_rings(s);
	for (i = 0; i < CHANNELS; i++) {
		struct channel *c = &s->chan[i];
		unsigned int n;

		if (c->pool) {
			for (n = 0; n < c->depth; n++)
				free_frame_buffer(&c->frames[n]);
			dma_pool_destroy(c->pool);
		}
		if (c->ring)
			tb_ring_free(c->ring);
		kvfree(c->frames);
		if (c->hop >= 0) {
			if (i == COMMAND || i == DATA_OUT)
				tb_xdomain_release_out_hopid(xd, c->hop);
			else
				tb_xdomain_release_in_hopid(xd, c->hop);
		}
		*c = (struct channel) { .hop = -1 };
	}
}

static int open_session(struct session *s)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	struct tdm_control reply;
	u32 caps;
	int ret, i;

	for (i = 0; i < CHANNELS; i++)
		s->chan[i].hop = -1;
	s->chan[COMMAND].hop = tb_xdomain_alloc_out_hopid(xd, -1);
	if (s->chan[COMMAND].hop < 0)
		return s->chan[COMMAND].hop;
	ret = setup_control(s, s->svc->prtcrevs ? TDM_NEW_LOGIN : TDM_LOGIN,
			    s->chan[COMMAND].hop, &reply);
	if (ret)
		return ret;
	s->login = true;
	if (reply.args[1] > INT_MAX)
		return -EPROTO;
	caps = reply.op == TDM_NEW_LOGIN_REPLY ? reply.args[2] : 0;
	s->frame_size = caps & TDM_CAP_FRAME_4K ? TB_MAX_FRAME_SIZE : TDM_FRAME_2K;
	s->max_frames = min(TDM_DATA_RING_FRAMES, s->transfer_kib * 1024 / s->frame_size);
	s->e2e = !(caps & TDM_CAP_NO_E2E);
	ret = open_channel(s, COMMAND, s->chan[COMMAND].hop);
	if (ret)
		return ret;
	ret = open_channel(s, RESPONSE, reply.args[1]);
	if (ret)
		return ret;
	ret = open_channel(s, DATA_OUT, -1);
	if (ret)
		return ret;
	ret = setup_control(s, TDM_ALLOCATE, s->chan[DATA_OUT].hop, &reply);
	if (ret)
		return ret;
	if (reply.args[2] != s->chan[DATA_OUT].hop || reply.args[1] > INT_MAX)
		return -EPROTO;
	ret = open_channel(s, DATA_IN, reply.args[1]);
	if (ret)
		return ret;
	ret = route(s, 0, true);
	if (ret)
		return ret;
	return route(s, 1, true);
}

static int reset_agent(struct session *s)
{
	struct wire_cmd *cmd = s->chan[COMMAND].frames[0].buf;
	int ret;

	cmd->protocol = utdm_uuid;
	cmd->type = cpu_to_le32(2);
	ret = post(&s->chan[COMMAND], 20, 1);
	if (ret)
		return ret;
	return wait_frames(s, COMMAND, 1, 0);
}

static int scsi_command(struct session *s, const u8 cdb[16], int dir, size_t bytes)
{
	struct wire_cmd *cmd = s->chan[COMMAND].frames[0].buf;
	struct channel *response = &s->chan[RESPONSE];
	struct wire_status *status = response->frames[0].buf;
	unsigned int count = DIV_ROUND_UP(bytes, s->frame_size);
	size_t size;
	int ret;

	memset(cmd, 0, sizeof(*cmd));
	cmd->protocol = utdm_uuid;
	cmd->tag = cpu_to_le32(2);
	cmd->length_lo = cpu_to_le32(bytes);
	if (bytes)
		cmd->hop = cpu_to_le32(s->chan[dir].hop);
	memcpy(cmd->cdb, cdb, sizeof(cmd->cdb));
	ret = post(response, 0, 1);
	if (ret)
		return ret;
	if (bytes && dir == DATA_IN) {
		ret = post(&s->chan[DATA_IN], 0, count);
		if (ret)
			return ret;
	}
	ret = post(&s->chan[COMMAND], sizeof(*cmd), 1);
	if (ret)
		return ret;
	ret = wait_frames(s, COMMAND, 1, 0);
	if (ret)
		return ret;
	if (bytes && dir == DATA_OUT) {
		ret = post(&s->chan[dir], bytes, count);
		if (ret)
			return ret;
		ret = wait_frames(s, dir, count, bytes);
		if (ret)
			return ret;
	}
	ret = wait_frames(s, RESPONSE, 1, 0);
	if (ret)
		return ret;
	size = tb_ring_frame_size(&response->frames[0].frame);
	if (!valid_status(status, size) || le32_to_cpu(status->tag) != 2 ||
	    status->result || status->status) {
		dev_err(&s->svc->dev, "SCSI %02x status frame: %*ph\n",
			cdb[0], (int)min_t(size_t, 48, size), status);
		return -EIO;
	}
	if (bytes && dir == DATA_IN)
		return wait_frames(s, dir, count, bytes);
	return 0;
}

static struct tdm_frame *data_slots(struct session *s, const struct tdm_io *io)
{
	return &s->chan[io->dir].frames[io->rq->tag * s->max_frames];
}

/* The IOMMU can merge physical fragments into a single DMA segment. */
static bool map_scatterlist(struct session *s, struct tdm_io *io)
{
	struct tdm_frame *slots = data_slots(s, io);
	struct device *dev = tb_ring_dma_device(s->chan[io->dir].ring);
	enum dma_data_direction dir = io->dir == DATA_OUT ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
	unsigned int nents = blk_rq_nr_phys_segments(io->rq);
	struct scatterlist *sg, *entry;
	unsigned int frames = 0, i;
	int mapped;

	if (!s->sg || s->frame_size != TB_MAX_FRAME_SIZE || nents < 2 ||
	    nents > s->max_frames || !IS_ALIGNED(blk_rq_bytes(io->rq), TB_MAX_FRAME_SIZE))
		return false;

	sg = s->sg + io->rq->tag * s->max_frames;
	sg_init_table(sg, nents);
	nents = blk_rq_map_sg(io->rq, sg);
	if (!nents)
		return false;
	for_each_sg(sg, entry, nents, i)
		if (!IS_ALIGNED(entry->offset | entry->length, TB_MAX_FRAME_SIZE))
			return false;

	mapped = dma_map_sg(dev, sg, nents, dir);
	if (!mapped)
		return false;
	for_each_sg(sg, entry, mapped, i) {
		if (!IS_ALIGNED(sg_dma_address(entry) | sg_dma_len(entry), TB_MAX_FRAME_SIZE))
			goto unmap;
		frames += sg_dma_len(entry) / TB_MAX_FRAME_SIZE;
	}
	if (frames != io->frames)
		goto unmap;

	frames = 0;
	for_each_sg(sg, entry, mapped, i) {
		dma_addr_t dma = sg_dma_address(entry);
		unsigned int offset;

		for (offset = 0; offset < sg_dma_len(entry); offset += TB_MAX_FRAME_SIZE) {
			slots[frames].frame.buffer_phy = dma + offset;
			slots[frames++].direct = true;
		}
	}
	io->sg = sg;
	io->sg_nents = nents;
	return true;

unmap:
	dma_unmap_sg(dev, sg, nents, dir);
	return false;
}

/*
 * NHI receive descriptors need 4 KiB of mapped memory even with a 2 KiB
 * negotiated frame size. Reserve the difference at the end of each mapping,
 * and bounce the frame in that space so DMA mappings never overlap.
 */
static void map_buffers(struct session *s, struct tdm_io *io)
{
	struct tdm_frame *slots = data_slots(s, io);
	struct device *dev = tb_ring_dma_device(s->chan[io->dir].ring);
	enum dma_data_direction dir = io->dir == DATA_OUT ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
	unsigned int frame_size = s->frame_size, direct_frames = 0;
	size_t guard = dir == DMA_FROM_DEVICE ? TB_MAX_FRAME_SIZE - frame_size : 0;
	size_t limit = dma_max_mapping_size(dev);
	struct req_iterator iter;
	struct bio_vec vec;
	size_t offset = 0;

	if (map_scatterlist(s, io))
		return;

	rq_for_each_bvec(vec, io->rq, iter) {
		size_t pos = ALIGN(offset, frame_size) - offset;
		unsigned int n = (offset + pos) / frame_size;
		bool tx_tail;

		offset += vec.bv_len;
		if (!IS_ALIGNED(vec.bv_offset + pos, frame_size))
			continue;
		tx_tail = dir == DMA_TO_DEVICE && offset == blk_rq_bytes(io->rq);

		while (pos < vec.bv_len) {
			size_t start = vec.bv_offset + pos;
			size_t length = min(vec.bv_len - pos, limit);
			struct page *page = vec.bv_page + start / PAGE_SIZE;
			unsigned int frames, i;
			dma_addr_t dma;

			if (!tx_tail || length < vec.bv_len - pos) {
				length = round_down(length, frame_size);
				if (length < frame_size + guard)
					break;
			}
			frames = DIV_ROUND_UP(length - guard, frame_size);
			dma = dma_map_page(dev, page, offset_in_page(start), length, dir);
			if (!dma_mapping_error(dev, dma)) {
				slots[n].mapping_size = length;
				for (i = 0; i < frames; i++) {
					slots[n + i].frame.buffer_phy = dma + i * frame_size;
					slots[n + i].direct = true;
				}
				direct_frames += frames;
			}
			n += DIV_ROUND_UP(length, frame_size);
			pos += length;
		}
	}
	io->bounce = direct_frames != io->frames;
}

static void copy_bounced_frames(struct session *s, struct tdm_io *io)
{
	struct tdm_frame *slots = data_slots(s, io);
	bool write = io->dir == DATA_OUT;
	unsigned int frame_size = s->frame_size;
	struct req_iterator iter;
	struct bio_vec vec;
	size_t offset = 0;

	rq_for_each_segment(vec, io->rq, iter) {
		size_t remaining = vec.bv_len;

		while (remaining) {
			size_t in_frame = offset % frame_size;
			struct tdm_frame *slot = &slots[offset / frame_size];
			size_t len = min(remaining, frame_size - in_frame);
			if (!slot->direct) {
				struct bio_vec part = vec;
				void *buf = slot->buf + in_frame;

				part.bv_offset += vec.bv_len - remaining;
				part.bv_len = len;
				if (write)
					memcpy_from_bvec(buf, &part);
				else
					memcpy_to_bvec(&part, buf);
			}
			remaining -= len;
			offset += len;
		}
	}
}

static void release_buffers(struct session *s, struct tdm_io *io, bool complete_read)
{
	struct tdm_frame *slots = data_slots(s, io);
	bool write = io->dir == DATA_OUT;
	struct device *dev = tb_ring_dma_device(s->chan[io->dir].ring);
	unsigned int n;

	if (io->sg)
		dma_unmap_sg(dev, io->sg, io->sg_nents, write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
	for (n = 0; n < io->frames; n++) {
		struct tdm_frame *slot = &slots[n];

		if (slot->mapping_size)
			dma_unmap_page(dev, slot->frame.buffer_phy, slot->mapping_size,
				       write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
		slot->mapping_size = 0;
	}
	if (complete_read && io->bounce)
		copy_bounced_frames(s, io);
	for (n = 0; n < io->frames; n++) {
		struct tdm_frame *slot = &slots[n];

		free_frame_buffer(slot);
		slot->frame.buffer_phy = 0;
		slot->direct = false;
	}
}

static void stop_io(struct session *s)
{
	WRITE_ONCE(s->failed, true);
	queue_work(s->wq, &s->work);
}

static void fail_session(struct session *s)
{
	if (!s->failed)
		s->reset_required = true;
	stop_io(s);
}

static void data_done(struct tb_ring *ring, struct ring_frame *frame, bool canceled)
{
	struct tdm_frame *slot = container_of(frame, struct tdm_frame, frame);
	struct session *s = slot->channel->session;
	struct tdm_io *io = slot->io;
	unsigned long flags;
	int ret = 0;

	if (!canceled && io->dir == DATA_IN)
		ret = check_frames(s, DATA_IN, data_slots(s, io), io->frames,
				   blk_rq_bytes(io->rq));
	spin_lock_irqsave(&s->lock, flags);
	dev_dbg(&s->svc->dev, "tag %u data complete (%d, %d)\n", io->tag, ret, canceled);
	if (canceled || ret)
		fail_session(s);
	else {
		slot->channel->active_frames -= io->frames;
		io->done |= TDM_DATA_DONE;
		queue_work(s->wq, &s->work);
	}
	spin_unlock_irqrestore(&s->lock, flags);
}

static int post_data(struct session *s, struct tdm_io *io)
{
	struct tdm_frame *slots = data_slots(s, io);

	slots[io->frames - 1].io = io;
	return enqueue(&s->chan[io->dir], slots, blk_rq_bytes(io->rq),
		       io->frames, data_done);
}

static void command_done(struct tb_ring *ring, struct ring_frame *frame, bool canceled)
{
	struct tdm_frame *slot = container_of(frame, struct tdm_frame, frame);
	struct session *s = slot->channel->session;
	struct tdm_io *io = slot->io;
	unsigned long flags;
	int ret = 0;

	/*
	 * Teardown stops and drains the command ring before stopping the
	 * data ring. It cannot release this request during the callback.
	 */
	if (!canceled && io->frames && io->dir == DATA_OUT && !READ_ONCE(s->failed))
		ret = post_data(s, io);
	spin_lock_irqsave(&s->lock, flags);
	if (canceled || ret) {
		fail_session(s);
	} else {
		io->done |= TDM_COMMAND_DONE;
		queue_work(s->wq, &s->work);
	}
	spin_unlock_irqrestore(&s->lock, flags);
}

static void status_done(struct tb_ring *ring, struct ring_frame *frame, bool canceled)
{
	struct tdm_frame *slot = container_of(frame, struct tdm_frame, frame);
	struct channel *c = slot->channel;
	struct session *s = c->session;
	const struct wire_status *status = slot->buf;
	unsigned int size = tb_ring_frame_size(frame);
	u32 tag;
	struct tdm_io *io;
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	if (s->failed)
		goto unlock;
	if (canceled || check_frames(s, RESPONSE, slot, 1, 0) ||
	    !valid_status(status, size)) {
		dev_err(&s->svc->dev, "invalid SCSI status frame\n");
		fail_session(s);
		goto unlock;
	}
	tag = le32_to_cpu(status->tag);
	io = tag >= 2 && tag - 2 < TDM_QUEUE_DEPTH ? s->by_tag[tag - 2] : NULL;
	if (!io || (io->done & TDM_STATUS_DONE)) {
		dev_err(&s->svc->dev, "unexpected SCSI status tag %u\n", tag);
		fail_session(s);
		goto unlock;
	}

	if (status->result || status->status) {
		dev_err_ratelimited(&s->svc->dev, "SCSI tag %u result %u status %#x\n",
				    tag, le32_to_cpu(status->result), status->status);
		if (status->result) {
			io->status = BLK_STS_TRANSPORT;
			fail_session(s);
			goto unlock;
		}
		io->status = scsi_error(s, status);
	}

	io->done |= TDM_STATUS_DONE;
	dev_dbg(&s->svc->dev, "tag %u status complete\n", tag);
	if (enqueue(c, slot, 0, 1, status_done))
		fail_session(s);
	else
		queue_work(s->wq, &s->work);
unlock:
	spin_unlock_irqrestore(&s->lock, flags);
}

static bool build_cdb(struct session *s, struct request *rq, u8 cdb[16])
{
	size_t bytes = blk_rq_bytes(rq);
	u32 sectors_per_block = s->block_size >> 9;
	u64 lba = div_u64(blk_rq_pos(rq), sectors_per_block);
	u32 blocks = bytes / s->block_size;
	bool write = req_op(rq) == REQ_OP_WRITE;

	switch (req_op(rq)) {
	case REQ_OP_FLUSH:
		cdb[0] = 0x35; /* SYNCHRONIZE CACHE(10) */
		return true;
	case REQ_OP_WRITE:
		if (!writable)
			return false;
		fallthrough;
	case REQ_OP_READ:
		if (!bytes || bytes > s->max_frames * s->frame_size ||
		    bytes % s->block_size || blk_rq_pos(rq) % sectors_per_block)
			return false;
		if (lba <= U32_MAX && blocks - 1 <= U32_MAX - lba) {
			cdb[0] = write ? 0x2a : 0x28;
			put_unaligned_be32(lba, cdb + 2);
			put_unaligned_be16(blocks, cdb + 7);
		} else {
			cdb[0] = write ? 0x8a : 0x88;
			put_unaligned_be64(lba, cdb + 2);
			put_unaligned_be32(blocks, cdb + 10);
		}
		return true;
	default:
		return false;
	}
}

static blk_status_t prepare_io(struct session *s, struct tdm_io *io)
{
	struct request *rq = io->rq;
	struct wire_cmd *cmd = s->chan[COMMAND].frames[rq->tag].buf;
	struct tdm_frame *slots;
	unsigned int n;

	memset(cmd, 0, sizeof(*cmd));
	if (!build_cdb(s, rq, cmd->cdb))
		return BLK_STS_IOERR;
	cmd->protocol = utdm_uuid;
	cmd->tag = cpu_to_le32(io->tag);
	cmd->length_lo = cpu_to_le32(blk_rq_bytes(rq));
	if (!io->frames)
		return BLK_STS_OK;

	cmd->hop = cpu_to_le32(s->chan[io->dir].hop);
	map_buffers(s, io);
	if (!io->bounce)
		return BLK_STS_OK;

	slots = data_slots(s, io);
	for (n = 0; n < io->frames; n++) {
		if (!slots[n].direct && alloc_frame_buffer(&slots[n], GFP_NOIO)) {
			release_buffers(s, io, false);
			return BLK_STS_RESOURCE;
		}
	}
	if (io->dir == DATA_OUT)
		copy_bounced_frames(s, io);
	return BLK_STS_OK;
}

static void submit_io(struct session *s, struct tdm_io *io)
{
	struct request *rq = io->rq;
	struct channel *c = &s->chan[COMMAND];
	struct tdm_frame *slot = &c->frames[rq->tag];
	const struct wire_cmd *cmd = slot->buf;
	unsigned long flags;
	int ret = 0;

	if (io->frames && io->dir == DATA_IN)
		ret = post_data(s, io);

	spin_lock_irqsave(&s->lock, flags);
	if (s->failed)
		goto unlock;
	dev_dbg(&s->svc->dev, "tag %u submit op %02x sector %llu bytes %u\n",
		io->tag, cmd->cdb[0], (u64)blk_rq_pos(rq), blk_rq_bytes(rq));
	slot->io = io;
	if (ret || enqueue(c, slot, sizeof(*cmd), 1, command_done))
		fail_session(s);
unlock:
	spin_unlock_irqrestore(&s->lock, flags);
}

static int start_session(struct session *s, u64 *sectors, u32 *block_size);

static int post_status_buffers(struct session *s)
{
	struct channel *c = &s->chan[RESPONSE];
	unsigned int i;
	int ret;

	for (i = 0; i < TDM_QUEUE_DEPTH; i++) {
		ret = enqueue(c, &c->frames[i], 0, 1, status_done);
		if (ret)
			return ret;
	}
	return 0;
}

/* Only the I/O worker can restart the rings, after all requests are retired. */
static void recover_session(struct session *s)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	unsigned long flags;
	unsigned int frame_size = s->frame_size;
	unsigned int max_frames = s->max_frames;
	u32 block_size;
	u64 sectors;
	int ret = -ENODEV;

	if (READ_ONCE(xd->is_unplugged) || !READ_ONCE(s->online))
		goto out;
	ret = management_reset(s);
	if (ret)
		goto out;
	/* A reset reply does not drain status packets already on the link. */
	close_session(s);
	if (READ_ONCE(xd->is_unplugged) || !READ_ONCE(s->online)) {
		ret = -ENODEV;
		goto out;
	}

	ret = start_session(s, &sectors, &block_size);
	if (ret)
		goto out;
	if (sectors != s->sectors || block_size != s->block_size ||
	    frame_size != s->frame_size || max_frames != s->max_frames)
		ret = -ESTALE;
out:
	spin_lock_irqsave(&s->lock, flags);
	if (!ret && (!s->online || READ_ONCE(xd->is_unplugged)))
		ret = -ENODEV;
	if (!ret) {
		ret = post_status_buffers(s);
		if (!ret)
			WRITE_ONCE(s->failed, false);
	}
	s->recovering = false;
	spin_unlock_irqrestore(&s->lock, flags);

	if (ret) {
		close_session(s);
		dev_warn(&s->svc->dev, "session recovery failed: %d\n", ret);
	} else {
		dev_info(&s->svc->dev, "session recovered\n");
	}
}

static struct tdm_io *claim_ready(struct session *s)
{
	struct tdm_io *io = list_first_entry_or_null(&s->ready, struct tdm_io, node);
	struct tdm_io *active;
	struct channel *data;
	bool flush;

	if (!io || s->flush_active)
		return NULL;
	data = &s->chan[io->dir];
	if (io->frames > TDM_DATA_RING_FRAMES - data->active_frames)
		return NULL;

	/*
	 * Wait for the preceding status. A failed SCSI command may leave
	 * its untagged DMA stream short, so it also needs confirmed data
	 * completion before another command can use the stream.
	 */
	flush = req_op(io->rq) == REQ_OP_FLUSH;
	if (flush && !list_empty(&s->active))
		return NULL;
	list_for_each_entry(active, &s->active, node) {
		if (!(active->done & TDM_STATUS_DONE) && (!duplex || active->dir == io->dir))
			return NULL;
		if (active->status && !(active->done & TDM_DATA_DONE))
			return NULL;
	}

	list_move_tail(&io->node, &s->active);
	data->active_frames += io->frames;
	s->by_tag[io->rq->tag] = io;
	s->flush_active = flush;
	return io;
}

/* Dispatch the next command before retiring DMA mappings from the last one. */
static void run_io(struct work_struct *work)
{
	struct session *s = container_of(work, struct session, work);
	struct tdm_io *io;
	unsigned long flags;
	blk_status_t status;
	bool failed;

	for (;;) {
		spin_lock_irqsave(&s->lock, flags);
		failed = s->failed;
		if (failed && s->chan[COMMAND].started) {
			spin_unlock_irqrestore(&s->lock, flags);
			stop_rings(s);
			continue;
		}

		io = failed ? NULL : claim_ready(s);
		if (io) {
			spin_unlock_irqrestore(&s->lock, flags);
			submit_io(s, io);
			continue;
		}

		io = list_first_entry_or_null(&s->active, struct tdm_io, node);
		if (io && (failed || io->done == (TDM_COMMAND_DONE | TDM_DATA_DONE |
						  TDM_STATUS_DONE))) {
			list_del(&io->node);
			if (!(io->done & TDM_DATA_DONE))
				s->chan[io->dir].active_frames -= io->frames;
			s->by_tag[io->rq->tag] = NULL;
			s->flush_active = false;
			spin_unlock_irqrestore(&s->lock, flags);
			if (io->frames)
				release_buffers(s, io,
						!failed && !io->status && io->dir == DATA_IN);
			status = io->status;
			if (failed && !status)
				status = BLK_STS_IOERR;
			blk_mq_end_request(io->rq, status);
			continue;
		}

		io = list_first_entry_or_null(&s->ready, struct tdm_io, node);
		if (io && failed) {
			list_del(&io->node);
			spin_unlock_irqrestore(&s->lock, flags);
			if (io->frames)
				release_buffers(s, io, false);
			blk_mq_end_request(io->rq, BLK_STS_IOERR);
			continue;
		}
		io = list_first_entry_or_null(&s->pending, struct tdm_io, node);
		if (!io) {
			if (failed && recover && s->online && s->reset_required) {
				s->reset_required = false;
				s->recovering = true;
				spin_unlock_irqrestore(&s->lock, flags);
				recover_session(s);
				continue;
			}
			spin_unlock_irqrestore(&s->lock, flags);
			return;
		}
		list_del(&io->node);
		spin_unlock_irqrestore(&s->lock, flags);
		status = failed ? BLK_STS_IOERR : prepare_io(s, io);
		if (status)
			blk_mq_end_request(io->rq, status);
		/* The worker is the only reader and writer of the ready list. */
		else
			list_add_tail(&io->node, &s->ready);
	}
}

static blk_status_t tdm_request(struct blk_mq_hw_ctx *hctx,
			       const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct session *s = rq->q->queuedata;
	struct tdm_io *io = blk_mq_rq_to_pdu(rq);
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	if (s->failed) {
		blk_status_t status = recover && s->online && (s->reset_required || s->recovering) ?
				      BLK_STS_RESOURCE : BLK_STS_IOERR;

		spin_unlock_irqrestore(&s->lock, flags);
		return status;
	}
	*io = (struct tdm_io) {
		.rq = rq,
		.tag = rq->tag + 2,
		.frames = DIV_ROUND_UP(blk_rq_bytes(rq), s->frame_size),
		.done = blk_rq_bytes(rq) ? 0 : TDM_DATA_DONE,
		.dir = req_op(rq) == REQ_OP_WRITE ? DATA_OUT : DATA_IN,
	};
	blk_mq_start_request(rq);
	list_add_tail(&io->node, &s->pending);
	queue_work(s->wq, &s->work);
	spin_unlock_irqrestore(&s->lock, flags);
	return BLK_STS_OK;
}

static enum blk_eh_timer_return tdm_timeout(struct request *rq)
{
	struct session *s = rq->q->queuedata;
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	if (!s->failed) {
		struct tdm_io *io = blk_mq_rq_to_pdu(rq);

		dev_err(&s->svc->dev, "SCSI tag %u timed out (completions %#x)\n",
			io->tag, io->done);
		fail_session(s);
	}
	spin_unlock_irqrestore(&s->lock, flags);
	return BLK_EH_RESET_TIMER;
}

static const struct blk_mq_ops tdm_mq_ops = {
	.queue_rq = tdm_request,
	.timeout = tdm_timeout,
};
static const struct block_device_operations tdm_disk_ops = { .owner = THIS_MODULE };

static int disk_capacity(struct session *s, u64 *sectors, u32 *block_size)
{
	u8 cdb[16] = { 0x25 }; /* READ CAPACITY(10) */
	struct tdm_frame *slot = &s->chan[DATA_IN].frames[0];
	u8 *data;
	u64 last;
	int ret;

	ret = alloc_frame_buffer(slot, GFP_NOIO);
	if (ret)
		return ret;
	data = slot->buf;
	ret = scsi_command(s, cdb, DATA_IN, 8);
	if (ret)
		return ret;
	last = get_unaligned_be32(data);
	*block_size = get_unaligned_be32(data + 4);
	if (last == U32_MAX) {
		cdb[0] = 0x9e;
		cdb[1] = 0x10; /* READ CAPACITY(16) service action */
		cdb[13] = 32;
		ret = scsi_command(s, cdb, DATA_IN, 32);
		if (ret)
			return ret;
		last = get_unaligned_be64(data);
		*block_size = get_unaligned_be32(data + 8);
	}
	if (!is_power_of_2(*block_size) || *block_size < 512 ||
	    *block_size > TB_MAX_FRAME_SIZE || last == U64_MAX ||
	    check_mul_overflow(last + 1, (u64)(*block_size >> 9), sectors))
		return -EOVERFLOW;
	return 0;
}

static int start_session(struct session *s, u64 *sectors, u32 *block_size)
{
	int ret;

	ret = open_session(s);
	if (ret)
		return ret;
	ret = reset_agent(s);
	if (ret)
		return ret;
	return disk_capacity(s, sectors, block_size);
}

static int verify_transfer_size(struct session *s)
{
	struct channel *in = &s->chan[DATA_IN];
	unsigned int bytes = round_down(s->max_frames * s->frame_size, s->block_size);
	unsigned int frames, i;
	u8 cdb[16] = { READ_10 };
	int ret;

	if (bytes <= SZ_1M || (bytes >> SECTOR_SHIFT) > s->sectors)
		return 0;
	frames = DIV_ROUND_UP(bytes, s->frame_size);
	for (i = 0; i < frames; i++) {
		ret = alloc_frame_buffer(&in->frames[i], GFP_NOIO);
		if (ret)
			return ret;
	}

	/* Qualify the transfer size before exposing the disk, using a read. */
	put_unaligned_be16(bytes / s->block_size, cdb + 7);
	ret = scsi_command(s, cdb, DATA_IN, bytes);
	if (ret)
		return ret;
	for (i = 1; i < frames; i++)
		free_frame_buffer(&in->frames[i]);
	return 0;
}

static int negotiate_session(struct session *s)
{
	int ret;

	s->transfer_kib = max_transfer_kib;
	for (;;) {
		ret = start_session(s, &s->sectors, &s->block_size);
		if (ret)
			return ret;
		ret = verify_transfer_size(s);
		if (!ret || (ret != -EIO && ret != -ETIMEDOUT && ret != -ENOMEM))
			return ret;

		/* Drop the old DMA stream before trying a smaller command. */
		close_session(s);
		s->transfer_kib = max(1024U, (s->max_frames * s->frame_size) / 2048);
		dev_info(&s->svc->dev, "large read failed (%d), retrying at %u KiB\n",
			 ret, s->transfer_kib);
	}
}

static void reconnect_session(struct work_struct *work)
{
	struct session *s = container_of(work, struct session, reconnect);
	struct request_queue *q = s->disk->queue;
	unsigned int frame_size = s->frame_size;
	unsigned int max_frames = s->max_frames;
	u32 block_size;
	u64 sectors;
	int ret;

	if (READ_ONCE(s->removing))
		return;

	ret = start_session(s, &sectors, &block_size);
	if (!ret && (sectors != s->sectors || block_size != s->block_size ||
		     frame_size != s->frame_size || max_frames != s->max_frames))
		ret = -ESTALE;

	spin_lock_irq(&s->lock);
	if (!ret && s->removing)
		ret = -ENODEV;
	if (!ret) {
		ret = post_status_buffers(s);
		if (!ret) {
			WRITE_ONCE(s->online, true);
			WRITE_ONCE(s->failed, false);
		}
	}
	spin_unlock_irq(&s->lock);
	if (ret) {
		close_session(s);
		dev_warn(&s->svc->dev, "resume login failed: %d\n", ret);
	}
	WRITE_ONCE(s->suspended, false);
	blk_mq_unquiesce_queue(q);
}

static int tdm_probe(struct tb_service *svc)
{
	struct queue_limits lim = { .features = BLK_FEAT_WRITE_CACHE };
	struct session *s;
	int ret;

	if (max_transfer_kib < max_t(unsigned int, 4, PAGE_SIZE >> 10) ||
	    max_transfer_kib > 8192 || data_irq_us > TDM_MAX_DATA_IRQ_US)
		return -EINVAL;

	s = devm_kzalloc(&svc->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->svc = svc;
	s->next_control_id = 1;
	spin_lock_init(&s->lock);
	INIT_LIST_HEAD(&s->pending);
	INIT_LIST_HEAD(&s->ready);
	INIT_LIST_HEAD(&s->active);
	INIT_WORK(&s->work, run_io);
	INIT_WORK(&s->reconnect, reconnect_session);
	ret = negotiate_session(s);
	if (ret)
		goto close;
	s->sg = kvcalloc(TDM_QUEUE_DEPTH * s->max_frames, sizeof(*s->sg), GFP_KERNEL);

	s->wq = alloc_ordered_workqueue("targetdm", 0);
	if (!s->wq) {
		ret = -ENOMEM;
		goto close;
	}
	ret = post_status_buffers(s);
	if (ret)
		goto destroy_workqueue;

	s->tags.ops = &tdm_mq_ops;
	s->tags.nr_hw_queues = 1;
	s->tags.queue_depth = TDM_QUEUE_DEPTH;
	s->tags.cmd_size = sizeof(struct tdm_io);
	s->tags.timeout = TDM_TIMEOUT;
	s->tags.numa_node = NUMA_NO_NODE;
	ret = blk_mq_alloc_tag_set(&s->tags);
	if (ret)
		goto destroy_workqueue;
	lim.max_hw_sectors = s->max_frames * (s->frame_size >> 9);
	lim.max_user_sectors = lim.max_hw_sectors;
	lim.max_segments = s->max_frames;
	lim.logical_block_size = lim.physical_block_size = s->block_size;
	s->disk = blk_mq_alloc_disk(&s->tags, &lim, s);
	if (IS_ERR(s->disk)) {
		ret = PTR_ERR(s->disk);
		goto free_tags;
	}
	s->disk->fops = &tdm_disk_ops;
	snprintf(s->disk->disk_name, DISK_NAME_LEN, "tdm-%s", dev_name(&svc->dev));
	set_capacity(s->disk, s->sectors);
	set_disk_ro(s->disk, !writable);
	ret = device_add_disk(&svc->dev, s->disk, NULL);
	if (ret)
		goto put;
	tb_service_set_drvdata(svc, s);
	spin_lock_irq(&s->lock);
	WRITE_ONCE(s->online, true);
	if (s->reset_required)
		queue_work(s->wq, &s->work);
	spin_unlock_irq(&s->lock);
	return 0;
put:
	put_disk(s->disk);
free_tags:
	blk_mq_free_tag_set(&s->tags);
destroy_workqueue:
	spin_lock_irq(&s->lock);
	stop_io(s);
	spin_unlock_irq(&s->lock);
	destroy_workqueue(s->wq);
close:
	close_session(s);
	kvfree(s->sg);
	return ret;
}

static void tdm_remove(struct tb_service *svc)
{
	struct session *s = tb_service_get_drvdata(svc);

	spin_lock_irq(&s->lock);
	WRITE_ONCE(s->removing, true);
	WRITE_ONCE(s->online, false);
	stop_io(s);
	spin_unlock_irq(&s->lock);
	cancel_work_sync(&s->reconnect);
	if (s->suspended)
		blk_mq_unquiesce_queue(s->disk->queue);
	del_gendisk(s->disk);
	destroy_workqueue(s->wq);
	put_disk(s->disk);
	blk_mq_free_tag_set(&s->tags);
	close_session(s);
	kvfree(s->sg);
}

static int tdm_suspend(struct device *dev)
{
	struct session *s = tb_service_get_drvdata(tb_to_service(dev));
	struct request_queue *q = s->disk->queue;
	unsigned int memflags;
	int ret;

	cancel_work_sync(&s->reconnect);
	if (s->suspended)
		return 0;
	if (writable) {
		ret = blkdev_issue_flush(s->disk->part0);
		if (ret)
			return ret;
	}

	memflags = blk_mq_freeze_queue(q);
	blk_mq_quiesce_queue(q);
	spin_lock_irq(&s->lock);
	WRITE_ONCE(s->online, false);
	stop_io(s);
	spin_unlock_irq(&s->lock);
	flush_workqueue(s->wq);
	close_session(s);
	WRITE_ONCE(s->suspended, true);
	blk_mq_unfreeze_queue(q, memflags);
	return 0;
}

static int tdm_resume(struct device *dev)
{
	struct session *s = tb_service_get_drvdata(tb_to_service(dev));

	if (READ_ONCE(s->suspended))
		queue_work(s->wq, &s->reconnect);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(tdm_pm_ops, tdm_suspend, tdm_resume);

static const struct tb_service_id tdm_ids[] = {
	{ .match_flags = TBSVC_MATCH_PROTOCOL_KEY | TBSVC_MATCH_PROTOCOL_ID |
			 TBSVC_MATCH_PROTOCOL_VERSION,
	  .protocol_key = "targetdm", .protocol_id = 1, .protocol_version = 1 },
	{}
};
MODULE_DEVICE_TABLE(tbsvc, tdm_ids);

static struct tb_service_driver tdm_driver = {
	.driver = {
		.owner = THIS_MODULE,
		.name = "targetdm",
		.pm = pm_sleep_ptr(&tdm_pm_ops),
	},
	.probe = tdm_probe, .remove = tdm_remove, .id_table = tdm_ids,
};
module_driver(tdm_driver, tb_register_service_driver, tb_unregister_service_driver);
MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("Apple Thunderbolt Target Disk Mode initiator");
