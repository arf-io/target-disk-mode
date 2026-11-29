// SPDX-License-Identifier: GPL-2.0
#include <linux/blk-mq.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/thunderbolt.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

static bool writable;
module_param(writable, bool, 0444);
MODULE_PARM_DESC(writable, "Allow writes to attached disks");

#define TDM_DATA_FRAMES 256
#define TDM_QUEUE_DEPTH 8
#define TDM_TIMEOUT (10 * HZ)
#define TDM_CAP_FRAME_4K BIT(1)
#define TDM_INITIATOR_CAPS (BIT(0) | TDM_CAP_FRAME_4K)
#define TDM_FRAME_2K 2048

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
	if (reply->id != id || !uuid_equal(&reply->protocol, &utdm_uuid) ||
	    !uuid_equal(&reply->initiator, &req.initiator) ||
	    !uuid_equal(&reply->target, &req.target) ||
	    words > sizeof(*reply) / sizeof(u32) - 3)
		return -EPROTO;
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
	size_t mapped;
};

struct channel {
	struct tb_ring *ring;
	struct session *session;
	struct tdm_frame *frames;
	unsigned int depth;
	struct completion done;
	int hop;
	bool canceled, started;
};

struct session {
	struct tb_service *svc;
	struct channel chan[CHANNELS];
	bool login, routed[2];
	spinlock_t lock;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct list_head pending, ready, active;
	struct tdm_io *by_tag[TDM_QUEUE_DEPTH];
	bool failed, flush_active, reset_required;
	unsigned int frame_size;
	u32 block_size;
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
	u32 tag;
	unsigned int frames;
	u8 done;
	blk_status_t status;
	enum channel_id dir;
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
};

static_assert(sizeof(struct wire_status) == 36);

static void frame_done(struct tb_ring *ring, struct ring_frame *frame, bool canceled)
{
	struct channel *c = container_of(frame, struct tdm_frame, frame)->channel;
	c->canceled = canceled;
	complete(&c->done);
}

static int open_channel(struct session *s, int i, int hop)
{
	struct channel *c = &s->chan[i];
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	bool tx = i == COMMAND || i == DATA_OUT;
	unsigned int n;

	c->hop = tx ? tb_xdomain_alloc_out_hopid(xd, hop) : tb_xdomain_alloc_in_hopid(xd, hop);
	if (c->hop < 0)
		return c->hop;
	if (hop >= 0 && c->hop != hop)
		return -EBUSY;
	c->session = s;
	c->depth = i >= DATA_OUT ? TDM_QUEUE_DEPTH * TDM_DATA_FRAMES : TDM_QUEUE_DEPTH;
	c->frames = kcalloc(c->depth, sizeof(*c->frames), GFP_KERNEL);
	if (!c->frames)
		return -ENOMEM;
	c->ring = tx ? tb_ring_alloc_tx(xd->tb->nhi, -1, max(8U, c->depth + 1),
				       RING_FLAG_FRAME) :
		tb_ring_alloc_rx(xd->tb->nhi, -1, max(8U, c->depth + 1),
				 RING_FLAG_FRAME, 0, BIT(1), BIT(2), NULL, NULL);
	if (!c->ring)
		return -ENOMEM;
	init_completion(&c->done);
	for (n = 0; n < c->depth; n++) {
		struct tdm_frame *slot = &c->frames[n];

		slot->buf = dma_alloc_coherent(tb_ring_dma_device(c->ring),
					      TB_MAX_FRAME_SIZE,
					      &slot->coherent_dma, GFP_KERNEL);
		if (!slot->buf)
			return -ENOMEM;
		slot->frame.buffer_phy = slot->coherent_dma;
		slot->channel = c;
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
		ret = c->ring->is_tx ? tb_ring_tx(c->ring, frame) : tb_ring_rx(c->ring, frame);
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

static void close_session(struct session *s)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	struct tdm_control reply;
	int i;

	if (s->login && !xd->is_unplugged) {
		int ret;

		if (s->reset_required) {
			ret = exchange(s->svc, 3, TDM_RESET, 0, &reply);
			if (!ret && reply.op != TDM_MGMT_ACK &&
			    (reply.op != TDM_STATUS || reply.args[0]))
				dev_warn(&s->svc->dev, "target rejected reset\n");
		}
		ret = exchange(s->svc, 4, TDM_LOGOUT, 0, &reply);
		if (!ret && (reply.op != TDM_STATUS || reply.args[0]))
			dev_warn(&s->svc->dev, "target rejected logout\n");
	}
	for (i = 1; i >= 0; i--)
		if (s->routed[i])
			route(s, i, false);
	stop_rings(s);
	for (i = 0; i < CHANNELS; i++) {
		struct channel *c = &s->chan[i];
		unsigned int n;

		if (c->ring) {
			for (n = 0; n < c->depth && c->frames[n].buf; n++)
				dma_free_coherent(tb_ring_dma_device(c->ring),
						  TB_MAX_FRAME_SIZE, c->frames[n].buf,
						  c->frames[n].coherent_dma);
			tb_ring_free(c->ring);
		}
		kfree(c->frames);
		if (c->hop < 0)
			continue;
		if (i == COMMAND || i == DATA_OUT)
			tb_xdomain_release_out_hopid(xd, c->hop);
		else
			tb_xdomain_release_in_hopid(xd, c->hop);
	}
}

static int open_session(struct session *s)
{
	struct tdm_control reply;
	int ret, i;

	for (i = 0; i < CHANNELS; i++)
		s->chan[i].hop = -1;
	ret = open_channel(s, COMMAND, -1);
	if (ret)
		return ret;
	ret = exchange(s->svc, 1, s->svc->prtcrevs ? TDM_NEW_LOGIN : TDM_LOGIN,
		       s->chan[COMMAND].hop, &reply);
	if (ret)
		return ret;
	if ((reply.op != TDM_NEW_LOGIN_REPLY && reply.op != TDM_LOGIN_REPLY) ||
	    reply.args[0])
		return -EPROTO;
	s->login = true;
	if (reply.args[1] > INT_MAX)
		return -EPROTO;
	s->frame_size = reply.op == TDM_NEW_LOGIN_REPLY &&
			(reply.args[2] & TDM_CAP_FRAME_4K) ? TB_MAX_FRAME_SIZE : TDM_FRAME_2K;
	ret = open_channel(s, RESPONSE, reply.args[1]);
	if (ret)
		return ret;
	ret = open_channel(s, DATA_OUT, -1);
	if (ret)
		return ret;
	ret = exchange(s->svc, 2, TDM_ALLOCATE, s->chan[DATA_OUT].hop, &reply);
	if (ret)
		return ret;
	if (reply.op != TDM_CONFIRM || reply.args[0] ||
	    reply.args[2] != s->chan[DATA_OUT].hop || reply.args[1] > INT_MAX)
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
	if (tb_ring_frame_size(&response->frames[0].frame) < sizeof(*status) ||
	    !uuid_equal(&status->protocol, &utdm_uuid) || le32_to_cpu(status->type) != 1 ||
	    le32_to_cpu(status->tag) != 2 || status->result || status->status) {
		dev_err(&s->svc->dev, "SCSI %02x status frame: %*ph\n",
			cdb[0], (int)min_t(size_t, 48, tb_ring_frame_size(&response->frames[0].frame)), status);
		return -EIO;
	}
	if (bytes && dir == DATA_IN)
		return wait_frames(s, dir, count, bytes);
	return 0;
}

static struct tdm_frame *data_slots(struct session *s, const struct tdm_io *io)
{
	return &s->chan[io->dir].frames[io->rq->tag * TDM_DATA_FRAMES];
}

/*
 * Each receive descriptor must be backed by a full frame because its size
 * is reported by the controller after DMA. Use the coherent buffer for
 * partial frames or frames that span discontiguous block segments.
 */
static void transfer_buffers(struct session *s, struct tdm_io *io, bool prepare)
{
	struct tdm_frame *slots = data_slots(s, io);
	struct device *dev = tb_ring_dma_device(s->chan[io->dir].ring);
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
			struct bio_vec part = vec;
			void *buf = slot->buf + in_frame;

			part.bv_offset += vec.bv_len - remaining;
			part.bv_len = len;
			if (prepare && len == TB_MAX_FRAME_SIZE &&
			    IS_ALIGNED(part.bv_offset, TB_MAX_FRAME_SIZE)) {
				dma_addr_t dma;

				dma = dma_map_page(dev, part.bv_page, part.bv_offset, len,
						   write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
				if (!dma_mapping_error(dev, dma)) {
					slot->frame.buffer_phy = dma;
					slot->mapped = len;
				}
			}
			if (!slot->mapped) {
				if (prepare && write)
					memcpy_from_bvec(buf, &part);
				else if (!prepare && !write)
					memcpy_to_bvec(&part, buf);
			}
			remaining -= len;
			offset += len;
		}
	}
}

static void unmap_buffers(struct session *s, struct tdm_io *io)
{
	struct tdm_frame *slots = data_slots(s, io);
	bool write = io->dir == DATA_OUT;
	struct device *dev = tb_ring_dma_device(s->chan[io->dir].ring);
	unsigned int n;

	for (n = 0; n < io->frames; n++) {
		struct tdm_frame *slot = &slots[n];

		if (!slot->mapped)
			continue;
		dma_unmap_page(dev, slot->frame.buffer_phy, slot->mapped,
			       write ? DMA_TO_DEVICE : DMA_FROM_DEVICE);
		slot->frame.buffer_phy = slot->coherent_dma;
		slot->mapped = 0;
	}
}

static void stop_io(struct session *s)
{
	s->failed = true;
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

	spin_lock_irqsave(&s->lock, flags);
	if (canceled || (!s->failed && io->frames && io->dir == DATA_OUT &&
			 post_data(s, io))) {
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
	u32 tag = le32_to_cpu(status->tag);
	struct tdm_io *io = NULL;
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	if (s->failed)
		goto unlock;
	if (tag >= 2 && tag - 2 < TDM_QUEUE_DEPTH)
		io = s->by_tag[tag - 2];
	if (canceled || check_frames(s, RESPONSE, slot, 1, 0) ||
	    size < sizeof(*status) || !uuid_equal(&status->protocol, &utdm_uuid) ||
	    le32_to_cpu(status->type) != 1 || status->lun ||
	    le16_to_cpu(status->sense_length) > size - sizeof(*status) ||
	    !io || (io->done & TDM_STATUS_DONE)) {
		dev_err(&s->svc->dev, "invalid SCSI status for tag %u\n", tag);
		fail_session(s);
		goto unlock;
	}

	if (status->result || status->status) {
		dev_err_ratelimited(&s->svc->dev, "SCSI tag %u result %u status %#x\n",
				    tag, le32_to_cpu(status->result), status->status);
		/*
		 * A failed data command can leave its untagged DMA stream
		 * short. Stop both directions before retiring later requests.
		 */
		if (io->frames || status->result) {
			fail_session(s);
			goto unlock;
		}
		io->status = BLK_STS_IOERR;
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
		if (!bytes || bytes > TDM_DATA_FRAMES * s->frame_size ||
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

static bool prepare_io(struct session *s, struct tdm_io *io)
{
	struct request *rq = io->rq;
	struct wire_cmd *cmd = s->chan[COMMAND].frames[rq->tag].buf;

	memset(cmd, 0, sizeof(*cmd));
	if (!build_cdb(s, rq, cmd->cdb))
		return false;
	cmd->protocol = utdm_uuid;
	cmd->tag = cpu_to_le32(io->tag);
	cmd->length_lo = cpu_to_le32(blk_rq_bytes(rq));
	if (io->frames) {
		cmd->hop = cpu_to_le32(s->chan[io->dir].hop);
		transfer_buffers(s, io, true);
	}
	return true;
}

static void submit_io(struct session *s, struct tdm_io *io)
{
	struct request *rq = io->rq;
	struct channel *c = &s->chan[COMMAND];
	struct tdm_frame *slot = &c->frames[rq->tag];
	const struct wire_cmd *cmd = slot->buf;

	list_move_tail(&io->node, &s->active);
	s->by_tag[rq->tag] = io;
	s->flush_active = req_op(rq) == REQ_OP_FLUSH;
	slot->io = io;
	dev_dbg(&s->svc->dev, "tag %u submit op %02x sector %llu bytes %u\n",
		io->tag, cmd->cdb[0], (u64)blk_rq_pos(rq), blk_rq_bytes(rq));
	if ((io->frames && io->dir == DATA_IN && post_data(s, io)) ||
	    enqueue(c, slot, sizeof(*cmd), 1, command_done))
		fail_session(s);
}

/*
 * The firmware can lose command frames sent before the preceding status.
 * Prepare DMA for queued requests while the current command is on the wire.
 * Once its status arrives, the next command can start while Linux finishes
 * retiring the previous command's descriptors. Flushes fence both stages.
 */
static void run_io(struct work_struct *work)
{
	struct session *s = container_of(work, struct session, work);
	struct tdm_io *io, *last;
	unsigned long flags;
	bool failed;

	for (;;) {
		spin_lock_irqsave(&s->lock, flags);
		failed = s->failed;
		if (failed && s->chan[COMMAND].started) {
			spin_unlock_irqrestore(&s->lock, flags);
			stop_rings(s);
			continue;
		}

		io = list_first_entry_or_null(&s->active, struct tdm_io, node);
		if (io && (failed || io->done == (TDM_COMMAND_DONE | TDM_DATA_DONE |
						  TDM_STATUS_DONE))) {
			list_del(&io->node);
			s->by_tag[io->rq->tag] = NULL;
			s->flush_active = false;
			spin_unlock_irqrestore(&s->lock, flags);
			if (io->frames) {
				if (!failed && io->dir == DATA_IN)
					transfer_buffers(s, io, false);
				unmap_buffers(s, io);
			}
			blk_mq_end_request(io->rq, failed ? BLK_STS_IOERR : io->status);
			continue;
		}

		io = list_first_entry_or_null(&s->ready, struct tdm_io, node);
		last = list_last_entry_or_null(&s->active, struct tdm_io, node);
		if (io && failed) {
			list_del(&io->node);
			spin_unlock_irqrestore(&s->lock, flags);
			if (io->frames)
				unmap_buffers(s, io);
			blk_mq_end_request(io->rq, BLK_STS_IOERR);
			continue;
		}
		if (io && !s->flush_active &&
		    (!last || ((last->done & TDM_STATUS_DONE) &&
			       req_op(io->rq) != REQ_OP_FLUSH))) {
			submit_io(s, io);
			spin_unlock_irqrestore(&s->lock, flags);
			continue;
		}

		io = list_first_entry_or_null(&s->pending, struct tdm_io, node);
		if (!io) {
			spin_unlock_irqrestore(&s->lock, flags);
			return;
		}
		list_del(&io->node);
		spin_unlock_irqrestore(&s->lock, flags);
		if (failed || !prepare_io(s, io))
			blk_mq_end_request(io->rq, BLK_STS_IOERR);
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
		spin_unlock_irqrestore(&s->lock, flags);
		return BLK_STS_IOERR;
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

static int disk_capacity(struct session *s, u64 *sectors)
{
	u8 cdb[16] = { 0x25 }; /* READ CAPACITY(10) */
	u8 *data = s->chan[DATA_IN].frames[0].buf;
	u64 last;
	int ret;

	ret = scsi_command(s, cdb, DATA_IN, 8);
	if (ret)
		return ret;
	last = get_unaligned_be32(data);
	s->block_size = get_unaligned_be32(data + 4);
	if (last == U32_MAX) {
		cdb[0] = 0x9e;
		cdb[1] = 0x10; /* READ CAPACITY(16) service action */
		cdb[13] = 32;
		ret = scsi_command(s, cdb, DATA_IN, 32);
		if (ret)
			return ret;
		last = get_unaligned_be64(data);
		s->block_size = get_unaligned_be32(data + 8);
	}
	if (!is_power_of_2(s->block_size) || s->block_size < 512 ||
	    s->block_size > TB_MAX_FRAME_SIZE || last == U64_MAX ||
	    check_mul_overflow(last + 1, (u64)(s->block_size >> 9), sectors))
		return -EOVERFLOW;
	return 0;
}

static int tdm_probe(struct tb_service *svc)
{
	struct queue_limits lim = { .features = BLK_FEAT_WRITE_CACHE };
	struct session *s;
	u64 sectors;
	int i, ret;

	s = devm_kzalloc(&svc->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->svc = svc;
	spin_lock_init(&s->lock);
	INIT_LIST_HEAD(&s->pending);
	INIT_LIST_HEAD(&s->ready);
	INIT_LIST_HEAD(&s->active);
	INIT_WORK(&s->work, run_io);
	ret = open_session(s);
	if (ret)
		goto close;
	ret = reset_agent(s);
	if (ret)
		goto close;
	ret = disk_capacity(s, &sectors);
	if (ret)
		goto close;

	s->wq = alloc_ordered_workqueue("targetdm", 0);
	if (!s->wq) {
		ret = -ENOMEM;
		goto close;
	}
	for (i = 0; i < TDM_QUEUE_DEPTH; i++) {
		struct channel *c = &s->chan[RESPONSE];

		ret = enqueue(c, &c->frames[i], 0, 1, status_done);
		if (ret)
			goto destroy_workqueue;
	}

	s->tags.ops = &tdm_mq_ops;
	s->tags.nr_hw_queues = 1;
	s->tags.queue_depth = TDM_QUEUE_DEPTH;
	s->tags.cmd_size = sizeof(struct tdm_io);
	s->tags.timeout = TDM_TIMEOUT;
	s->tags.numa_node = NUMA_NO_NODE;
	ret = blk_mq_alloc_tag_set(&s->tags);
	if (ret)
		goto destroy_workqueue;
	lim.max_hw_sectors = TDM_DATA_FRAMES * (s->frame_size >> 9);
	lim.max_segments = TDM_DATA_FRAMES;
	lim.logical_block_size = lim.physical_block_size = s->block_size;
	s->disk = blk_mq_alloc_disk(&s->tags, &lim, s);
	if (IS_ERR(s->disk)) {
		ret = PTR_ERR(s->disk);
		goto free_tags;
	}
	s->disk->fops = &tdm_disk_ops;
	snprintf(s->disk->disk_name, DISK_NAME_LEN, "tdm-%s", dev_name(&svc->dev));
	set_capacity(s->disk, sectors);
	set_disk_ro(s->disk, !writable);
	ret = device_add_disk(&svc->dev, s->disk, NULL);
	if (ret)
		goto put;
	tb_service_set_drvdata(svc, s);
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
	return ret;
}

static void tdm_remove(struct tb_service *svc)
{
	struct session *s = tb_service_get_drvdata(svc);

	spin_lock_irq(&s->lock);
	stop_io(s);
	spin_unlock_irq(&s->lock);
	del_gendisk(s->disk);
	destroy_workqueue(s->wq);
	put_disk(s->disk);
	blk_mq_free_tag_set(&s->tags);
	close_session(s);
}

static const struct tb_service_id tdm_ids[] = {
	{ .match_flags = TBSVC_MATCH_PROTOCOL_KEY | TBSVC_MATCH_PROTOCOL_ID |
			 TBSVC_MATCH_PROTOCOL_VERSION,
	  .protocol_key = "targetdm", .protocol_id = 1, .protocol_version = 1 },
	{}
};
MODULE_DEVICE_TABLE(tbsvc, tdm_ids);

static struct tb_service_driver tdm_driver = {
	.driver = { .owner = THIS_MODULE, .name = "targetdm" },
	.probe = tdm_probe, .remove = tdm_remove, .id_table = tdm_ids,
};
module_driver(tdm_driver, tb_register_service_driver, tb_unregister_service_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Apple Thunderbolt Target Disk Mode initiator");
