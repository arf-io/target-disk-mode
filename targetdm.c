// SPDX-License-Identifier: GPL-2.0
#include <linux/blk-mq.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/thunderbolt.h>
#include <linux/unaligned.h>

static bool writable;
module_param(writable, bool, 0444);
MODULE_PARM_DESC(writable, "Allow writes to attached disks");

enum tdm_op {
	TDM_LOGOUT = 2, TDM_STATUS = 4,
	TDM_ALLOCATE = 5, TDM_CONFIRM = 6, TDM_NEW_LOGIN = 10,
	TDM_NEW_LOGIN_REPLY = 11,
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
	int ret;

	if (op == TDM_NEW_LOGIN) {
		req.args[1] = hop;
		req.args[2] = 3;
		bytes = sizeof(req);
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
	if (reply->id != id || !uuid_equal(&reply->protocol, &utdm_uuid) ||
	    !uuid_equal(&reply->initiator, &req.initiator) ||
	    !uuid_equal(&reply->target, &req.target) ||
	    (reply->length & 0x3f) < (op == TDM_LOGOUT ? 15 : 17))
		return -EPROTO;
	return 0;
}

enum channel_id { COMMAND, RESPONSE, DATA_OUT, DATA_IN, CHANNELS };

struct channel {
	struct tb_ring *ring;
	struct ring_frame frame;
	struct completion done;
	void *buf;
	int hop;
	bool canceled;
};

struct session {
	struct tb_service *svc;
	struct channel chan[CHANNELS];
	bool login, routed[2];
	struct mutex io;
	bool failed;
	u32 block_size;
	struct blk_mq_tag_set tags;
	struct gendisk *disk;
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
	struct channel *c = container_of(frame, struct channel, frame);
	c->canceled = canceled;
	complete(&c->done);
}

static int open_channel(struct session *s, int i, int hop)
{
	struct channel *c = &s->chan[i];
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	bool tx = i == COMMAND || i == DATA_OUT;

	c->hop = tx ? tb_xdomain_alloc_out_hopid(xd, hop) : tb_xdomain_alloc_in_hopid(xd, hop);
	if (c->hop < 0)
		return c->hop;
	if (hop >= 0 && c->hop != hop)
		return -EBUSY;
	c->ring = tx ? tb_ring_alloc_tx(xd->tb->nhi, -1, 8, RING_FLAG_FRAME) :
		tb_ring_alloc_rx(xd->tb->nhi, -1, 8, RING_FLAG_FRAME, 0, BIT(1), BIT(2), NULL, NULL);
	if (!c->ring)
		return -ENOMEM;
	init_completion(&c->done);
	c->frame.callback = frame_done;
	c->buf = dma_alloc_coherent(tb_ring_dma_device(c->ring), TB_MAX_FRAME_SIZE,
				    &c->frame.buffer_phy, GFP_KERNEL);
	if (!c->buf)
		return -ENOMEM;
	tb_ring_start(c->ring);
	return 0;
}

static int post(struct channel *c, size_t bytes)
{
	reinit_completion(&c->done);
	c->canceled = false;
	c->frame.flags = 0;
	c->frame.size = bytes % TB_MAX_FRAME_SIZE;
	c->frame.sof = 1;
	c->frame.eof = 2;
	return c->ring->is_tx ? tb_ring_tx(c->ring, &c->frame) : tb_ring_rx(c->ring, &c->frame);
}

static int wait_frame(struct session *s, int i)
{
	struct channel *c = &s->chan[i];

	if (!wait_for_completion_timeout(&c->done, msecs_to_jiffies(4000))) {
		dev_err(&s->svc->dev, "timeout on channel %d\n", i);
		return -ETIMEDOUT;
	}
	if (c->canceled || (!c->ring->is_tx &&
	    ((c->frame.flags & (RING_DESC_CRC_ERROR | RING_DESC_BUFFER_OVERRUN)) ||
	     c->frame.eof != 2))) {
		dev_err(&s->svc->dev, "channel %d canceled %d flags %x sof %u eof %u size %u\n",
			i, c->canceled, c->frame.flags, c->frame.sof, c->frame.eof, c->frame.size);
		return -EIO;
	}
	return 0;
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

static void close_session(struct session *s)
{
	struct tb_xdomain *xd = tb_service_parent(s->svc);
	struct tdm_control reply;
	int i;

	if (s->login && !xd->is_unplugged)
		exchange(s->svc, 4, TDM_LOGOUT, 0, &reply);
	for (i = 1; i >= 0; i--)
		if (s->routed[i])
			route(s, i, false);
	for (i = 0; i < CHANNELS; i++) {
		struct channel *c = &s->chan[i];

		if (c->buf) {
			tb_ring_stop(c->ring);
			dma_free_coherent(tb_ring_dma_device(c->ring), TB_MAX_FRAME_SIZE,
					  c->buf, c->frame.buffer_phy);
		}
		if (c->ring)
			tb_ring_free(c->ring);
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
	ret = exchange(s->svc, 1, TDM_NEW_LOGIN, s->chan[COMMAND].hop, &reply);
	if (ret)
		return ret;
	if (reply.op != TDM_NEW_LOGIN_REPLY || reply.args[0])
		return -EPROTO;
	s->login = true;
	if (!(reply.args[2] & 2) || reply.args[1] > INT_MAX)
		return -EOPNOTSUPP;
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
	struct wire_cmd *cmd = s->chan[COMMAND].buf;
	int ret;

	cmd->protocol = utdm_uuid;
	cmd->type = cpu_to_le32(2);
	ret = post(&s->chan[COMMAND], 20);
	if (ret)
		return ret;
	return wait_frame(s, COMMAND);
}

static int scsi_command(struct session *s, const u8 cdb[16], int dir, size_t bytes)
{
	struct wire_cmd *cmd = s->chan[COMMAND].buf;
	struct channel *response = &s->chan[RESPONSE];
	struct wire_status *status = response->buf;
	int ret;

	memset(cmd, 0, sizeof(*cmd));
	cmd->protocol = utdm_uuid;
	cmd->tag = cpu_to_le32(2);
	cmd->length_lo = cpu_to_le32(bytes);
	if (bytes)
		cmd->hop = cpu_to_le32(s->chan[dir].hop);
	memcpy(cmd->cdb, cdb, sizeof(cmd->cdb));
	ret = post(response, 0);
	if (ret)
		return ret;
	if (bytes && dir == DATA_IN) {
		ret = post(&s->chan[DATA_IN], 0);
		if (ret)
			return ret;
	}
	ret = post(&s->chan[COMMAND], sizeof(*cmd));
	if (ret)
		return ret;
	ret = wait_frame(s, COMMAND);
	if (ret)
		return ret;
	if (bytes && dir == DATA_OUT) {
		ret = post(&s->chan[dir], bytes);
		if (ret)
			return ret;
		ret = wait_frame(s, dir);
		if (ret)
			return ret;
	}
	ret = wait_frame(s, RESPONSE);
	if (ret)
		return ret;
	if (tb_ring_frame_size(&response->frame) < sizeof(*status) ||
	    !uuid_equal(&status->protocol, &utdm_uuid) || le32_to_cpu(status->type) != 1 ||
	    le32_to_cpu(status->tag) != 2 || status->result || status->status) {
		dev_err(&s->svc->dev, "SCSI %02x status frame: %*ph\n",
			cdb[0], (int)min_t(size_t, 48, tb_ring_frame_size(&response->frame)), status);
		return -EIO;
	}
	if (bytes && dir == DATA_IN) {
		ret = wait_frame(s, dir);
		if (!ret && tb_ring_frame_size(&s->chan[dir].frame) != bytes)
			ret = -EMSGSIZE;
	}
	return ret;
}

static void copy_request(struct request *rq, void *buf, bool to_disk)
{
	struct req_iterator iter;
	struct bio_vec vec;

	rq_for_each_segment(vec, rq, iter) {
		if (to_disk)
			memcpy_from_bvec(buf, &vec);
		else
			memcpy_to_bvec(&vec, buf);
		buf += vec.bv_len;
	}
}

/* Limit commands to one DMA frame and one outstanding tag. After an ambiguous
 * completion the session must be torn down before these buffers can be reused. */
static blk_status_t tdm_request(struct blk_mq_hw_ctx *hctx,
				const struct blk_mq_queue_data *bd)
{
	struct request *rq = bd->rq;
	struct session *s = rq->q->queuedata;
	size_t bytes = blk_rq_bytes(rq);
	u64 lba = div_u64(blk_rq_pos(rq), s->block_size >> 9);
	bool write = req_op(rq) == REQ_OP_WRITE;
	int dir = write ? DATA_OUT : DATA_IN;
	u8 cdb[16] = {};
	int ret = -EIO;

	blk_mq_start_request(rq);
	mutex_lock(&s->io);
	if (s->failed || (write && !writable))
		goto done;

	switch (req_op(rq)) {
	case REQ_OP_FLUSH:
		cdb[0] = 0x35; /* SYNCHRONIZE CACHE(10) */
		break;
	case REQ_OP_READ:
	case REQ_OP_WRITE:
		if (!bytes || bytes > TB_MAX_FRAME_SIZE || bytes % s->block_size ||
		    blk_rq_pos(rq) % (s->block_size >> 9))
			goto done;
		if (lba <= U32_MAX && lba + bytes / s->block_size - 1 <= U32_MAX) {
			cdb[0] = write ? 0x2a : 0x28;
			put_unaligned_be32(lba, cdb + 2);
			put_unaligned_be16(bytes / s->block_size, cdb + 7);
		} else {
			cdb[0] = write ? 0x8a : 0x88;
			put_unaligned_be64(lba, cdb + 2);
			put_unaligned_be32(bytes / s->block_size, cdb + 10);
		}
		if (write)
			copy_request(rq, s->chan[dir].buf, true);
		break;
	default:
		ret = -EOPNOTSUPP;
		goto done;
	}
	ret = scsi_command(s, cdb, dir, bytes);
	if (ret)
		s->failed = true;
	else if (req_op(rq) == REQ_OP_READ)
		copy_request(rq, s->chan[dir].buf, false);
done:
	mutex_unlock(&s->io);
	blk_mq_end_request(rq, errno_to_blk_status(ret));
	return BLK_STS_OK;
}

static const struct blk_mq_ops tdm_mq_ops = { .queue_rq = tdm_request };
static const struct block_device_operations tdm_disk_ops = { .owner = THIS_MODULE };

static int disk_capacity(struct session *s, u64 *sectors)
{
	u8 cdb[16] = { 0x25 }; /* READ CAPACITY(10) */
	u8 *data = s->chan[DATA_IN].buf;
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
	struct queue_limits lim = { .max_hw_sectors = TB_MAX_FRAME_SIZE >> 9,
				    .features = BLK_FEAT_WRITE_CACHE };
	struct session *s;
	u64 sectors;
	int ret;

	s = devm_kzalloc(&svc->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->svc = svc;
	mutex_init(&s->io);
	ret = open_session(s);
	if (ret)
		goto close;
	ret = reset_agent(s);
	if (ret)
		goto close;
	ret = disk_capacity(s, &sectors);
	if (ret)
		goto close;

	s->tags.ops = &tdm_mq_ops;
	s->tags.nr_hw_queues = 1;
	s->tags.queue_depth = 1;
	s->tags.numa_node = NUMA_NO_NODE;
	s->tags.flags = BLK_MQ_F_BLOCKING;
	ret = blk_mq_alloc_tag_set(&s->tags);
	if (ret)
		goto close;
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
close:
	close_session(s);
	return ret;
}

static void tdm_remove(struct tb_service *svc)
{
	struct session *s = tb_service_get_drvdata(svc);

	mutex_lock(&s->io);
	s->failed = true;
	mutex_unlock(&s->io);
	del_gendisk(s->disk);
	put_disk(s->disk);
	blk_mq_free_tag_set(&s->tags);
	close_session(s);
}

static const struct tb_service_id tdm_ids[] = {
	{ .match_flags = TBSVC_MATCH_PROTOCOL_KEY | TBSVC_MATCH_PROTOCOL_ID |
			 TBSVC_MATCH_PROTOCOL_VERSION | TBSVC_MATCH_PROTOCOL_REVISION,
	  .protocol_key = "targetdm", .protocol_id = 1, .protocol_version = 1,
	  .protocol_revision = 2 },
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
